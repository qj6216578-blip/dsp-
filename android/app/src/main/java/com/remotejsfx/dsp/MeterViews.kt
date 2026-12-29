package com.remotejsfx.dsp

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RadialGradient
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.SweepGradient
import android.graphics.Typeface
import android.view.MotionEvent
import android.view.View
import java.util.Locale
import kotlin.math.PI
import kotlin.math.cos
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin

data class MeterSnapshot(
    val momentaryLufs: Float = -70f,
    val shortTermLufs: Float = -70f,
    val integratedLufs: Float = -70f,
    val lraLu: Float = 0f,
    val truePeakL: Float = -90f,
    val truePeakR: Float = -90f,
    val rmsL: Float = -90f,
    val rmsR: Float = -90f,
    val rmsM: Float = -90f,
    val phaseCorr: Float = 1f,
    val stereoWidth: Float = 0f,
    val spectrumAvg: FloatArray = FloatArray(64) { -90f },
    val spectrumMax: FloatArray = FloatArray(64) { -90f },
    val phaseBins: FloatArray = FloatArray(64) { -90f },
    val vocalDeltaDb: Float = 0f,
    val vocalState: Int = 0, // 0=none, 1=idle/gate, 2=active singing
    val phaseLrDb: FloatArray = FloatArray(64),
    val phaseLrValid: Boolean = false
)

/**
 * Built-in offline annual commercial-release loudness benchmarks.
 * Add a new entry each year (2027, 2028, ...) to track how top real-world releases evolve
 * without requiring runtime internet access.
 */
data class DensityRange(
    val mLo: Float, val mHi: Float,
    val sLo: Float, val sHi: Float,
    val iLo: Float, val iHi: Float,
    val lraLo: Float, val lraHi: Float
)

data class YearlyLoudnessBenchmark(
    val year: Int,
    val label: String,
    val sampleNote: String,
    val tpCeilingDb: Float,
    val sparse: DensityRange,
    val balanced: DensityRange,
    val dense: DensityRange
)

val YEARLY_LOUDNESS_BENCHMARKS: List<YearlyLoudnessBenchmark> = listOf(
    YearlyLoudnessBenchmark(
        year = 2026,
        label = "2026",
        sampleNote = "314,876 tracks median -9.5 LUFS; Pop median -10.1 LUFS; competitive masters -6/-3 LUFS",
        tpCeilingDb = -1.0f,
        sparse = DensityRange(
            mLo = -14.5f, mHi = -5.5f,
            sLo = -13.5f, sHi = -6.5f,
            iLo = -13.0f, iHi = -6.5f,
            lraLo = 4.0f, lraHi = 12.5f
        ),
        balanced = DensityRange(
            mLo = -12.5f, mHi = -4.0f,
            sLo = -11.5f, sHi = -5.5f,
            iLo = -11.0f, iHi = -6.0f,
            lraLo = 3.5f, lraHi = 9.5f
        ),
        dense = DensityRange(
            mLo = -11.5f, mHi = -3.0f,
            sLo = -10.5f, sHi = -5.0f,
            iLo = -10.5f, iHi = -5.5f,
            lraLo = 3.0f, lraHi = 8.5f
        )
    )
    // Future annual updates: append YearlyLoudnessBenchmark(year = 2027, ...) here.
)

private fun buildSmoothPath(xs: FloatArray, ys: FloatArray, count: Int, outPath: Path, fillPath: Path? = null, baseBottom: Float = 0f) {
    outPath.reset()
    fillPath?.reset()
    if (count <= 0) return
    outPath.moveTo(xs[0], ys[0])
    if (fillPath != null) {
        fillPath.moveTo(xs[0], baseBottom)
        fillPath.lineTo(xs[0], ys[0])
    }
    if (count == 1) {
        if (fillPath != null) {
            fillPath.lineTo(xs[0], baseBottom)
            fillPath.close()
        }
        return
    }
    for (i in 0 until count - 1) {
        val x0 = xs[max(0, i - 1)]
        val y0 = ys[max(0, i - 1)]
        val x1 = xs[i]
        val y1 = ys[i]
        val x2 = xs[i + 1]
        val y2 = ys[i + 1]
        val x3 = xs[min(count - 1, i + 2)]
        val y3 = ys[min(count - 1, i + 2)]
        val c1x = x1 + (x2 - x0) / 6f
        val c1y = y1 + (y2 - y0) / 6f
        val c2x = x2 - (x3 - x1) / 6f
        val c2y = y2 - (y3 - y1) / 6f
        outPath.cubicTo(c1x, c1y, c2x, c2y, x2, y2)
        fillPath?.cubicTo(c1x, c1y, c2x, c2y, x2, y2)
    }
    if (fillPath != null) {
        fillPath.lineTo(xs[count - 1], baseBottom)
        fillPath.close()
    }
}


private data class MeterPalette(
    val isDark: Boolean,
    val bgTop: Int,
    val bgMid: Int,
    val bgBot: Int,
    val cardFill: Int,
    val cardRimLight: Int,
    val cardRimDark: Int,
    val grid: Int,
    val zeroLine: Int,
    val textPrimary: Int,
    val textMuted: Int,
    val teal: Int,
    val tealGlow: Int,
    val emerald: Int,
    val amber: Int,
    val amberBand: Int,
    val red: Int,
    val blue: Int,
    val blueGlow: Int,
    val meterOff: Int,
    val pillBg: Int,
    val pillSelBg: Int
)

private fun meterPalette(isDark: Boolean): MeterPalette = if (isDark) {
    MeterPalette(
        isDark = true,
        bgTop = Color.parseColor("#090D14"),
        bgMid = Color.parseColor("#111926"),
        bgBot = Color.parseColor("#0B1018"),
        cardFill = Color.parseColor("#D4141C28"),
        cardRimLight = Color.parseColor("#3894A3B8"),
        cardRimDark = Color.parseColor("#9904070B"),
        grid = Color.parseColor("#2A334155"),
        zeroLine = Color.parseColor("#66475569"),
        textPrimary = Color.parseColor("#F1F5F9"),
        textMuted = Color.parseColor("#94A3B8"),
        teal = Color.parseColor("#3CE6B8"),
        tealGlow = Color.parseColor("#383CE6B8"),
        emerald = Color.parseColor("#34D399"),
        amber = Color.parseColor("#F59E0B"),
        amberBand = Color.parseColor("#1EF59E0B"),
        red = Color.parseColor("#F87171"),
        blue = Color.parseColor("#38BDF8"),
        blueGlow = Color.parseColor("#3838BDF8"),
        meterOff = Color.parseColor("#202A3A"),
        pillBg = Color.parseColor("#1A2332"),
        pillSelBg = Color.parseColor("#14532D")
    )
} else {
    // Locked-in muted slate-blue frosted glass daylight theme (zero harsh white glare)
    MeterPalette(
        isDark = false,
        bgTop = Color.parseColor("#6E7F93"),
        bgMid = Color.parseColor("#8394A6"),
        bgBot = Color.parseColor("#768899"),
        cardFill = Color.parseColor("#9EAAB8C8"),
        cardRimLight = Color.parseColor("#88E2E8F0"),
        cardRimDark = Color.parseColor("#381E293B"),
        grid = Color.parseColor("#38334155"),
        zeroLine = Color.parseColor("#88334155"),
        textPrimary = Color.parseColor("#111827"),
        textMuted = Color.parseColor("#334155"),
        teal = Color.parseColor("#0F766E"),
        tealGlow = Color.parseColor("#380F766E"),
        emerald = Color.parseColor("#059669"),
        amber = Color.parseColor("#D97706"),
        amberBand = Color.parseColor("#28D97706"),
        red = Color.parseColor("#DC2626"),
        blue = Color.parseColor("#2563EB"),
        blueGlow = Color.parseColor("#332563EB"),
        meterOff = Color.parseColor("#55475569"),
        pillBg = Color.parseColor("#6694A3B8"),
        pillSelBg = Color.parseColor("#33059669")
    )
}

private fun zeroLineOrGrid(pal: MeterPalette): Paint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
    color = if (pal.isDark) Color.parseColor("#88CBD5E1") else Color.parseColor("#88111827")
    strokeWidth = 1.4f
    pathEffect = DashPathEffect(floatArrayOf(6f, 5f), 0f)
}

private var cachedAmbientShader: LinearGradient? = null
private var cachedAmbientW = -1f
private var cachedAmbientH = -1f
private var cachedAmbientDark = true

private fun drawAmbientBg(canvas: Canvas, w: Float, h: Float, pal: MeterPalette, p: Paint) {
    if (cachedAmbientShader == null || w != cachedAmbientW || h != cachedAmbientH || pal.isDark != cachedAmbientDark) {
        cachedAmbientW = w
        cachedAmbientH = h
        cachedAmbientDark = pal.isDark
        cachedAmbientShader = LinearGradient(0f, 0f, w, h, intArrayOf(pal.bgTop, pal.bgMid, pal.bgBot), floatArrayOf(0f, 0.5f, 1f), Shader.TileMode.CLAMP)
    }
    p.shader = cachedAmbientShader
    canvas.drawRect(0f, 0f, w, h, p)
    p.shader = null
}

private fun drawFrostedCard(
    canvas: Canvas,
    rect: RectF,
    radius: Float,
    pal: MeterPalette,
    fillP: Paint,
    rimP: Paint,
    overrideFill: Int? = null
) {
    // Zero-allocation frosted card (no per-frame LinearGradient churn on mobile GPU)
    fillP.color = if (pal.isDark) Color.parseColor("#40000000") else Color.parseColor("#221E293B")
    canvas.drawRoundRect(rect.left + 1.5f, rect.top + 3f, rect.right + 1.5f, rect.bottom + 3f, radius, radius, fillP)

    fillP.color = overrideFill ?: pal.cardFill
    canvas.drawRoundRect(rect, radius, radius, fillP)

    rimP.style = Paint.Style.STROKE
    rimP.strokeWidth = 1.4f
    rimP.color = pal.cardRimDark
    canvas.drawRoundRect(rect, radius, radius, rimP)
    rimP.color = pal.cardRimLight
    canvas.drawLine(rect.left + radius * 0.7f, rect.top + 0.8f, rect.right - radius * 0.7f, rect.top + 0.8f, rimP)
}

/**
 * View 1: Modern Studio Loudness Radar + Landscape Global Song Loudness Timeline.
 * Zero extra bandwidth: records history locally from incoming MeterSnapshot frames.
 */
class LoudnessRadarView(context: Context) : View(context) {
    private var isDarkMode = true
    private var pal = meterPalette(true)
    fun setDarkMode(dark: Boolean) {
        if (isDarkMode == dark) return
        isDarkMode = dark
        pal = meterPalette(dark)
        applyPalette()
        invalidate()
    }
    private fun applyPalette() {
        tracePaint.color = pal.teal
        traceGlowPaint.color = pal.tealGlow
        sweepLinePaint.color = pal.teal
        dashedGreenPaint.color = pal.emerald
        dashedOrangePaint.color = pal.amber
        lraBandPaint.color = pal.amberBand
        gridPaint.color = pal.grid
        ringPaint.color = pal.grid
        textPaint.color = pal.textMuted
        valuePaint.color = pal.textPrimary
    }
    private var snap = MeterSnapshot()
    private val periodsSec = intArrayOf(30, 60, 180, 240, 360, 600)
    private val periodLabels = arrayOf("30s", "1m", "3m", "4m", "6m", "10m")
    private var selectedPeriodIdx = 2 // 3m default

    private val radarCap = 360
    private val radarShortHist = FloatArray(radarCap) { -70f }
    private var radarWriteIdx = 0
    private var radarFilled = 0
    private var lastRadarSampleMs = 0L

    // Full-song global loudness timeline (landscape only)
    private val timelineMax = 1200
    private val timelineShort = FloatArray(timelineMax) { -70f }
    private val timelineMom = FloatArray(timelineMax) { -70f }
    private val timelineTp = FloatArray(timelineMax) { -90f }
    private val timelineVocalDelta = FloatArray(timelineMax) { 0f }
    private val timelineVocalAct = ByteArray(timelineMax) { 0 }
    private var showTpVocalTimeline = false
    private val tpCardRect = RectF()
    private val metricCardRects = Array(5) { RectF() }
    private var displayTpHold = -90f
    private var displayTpHoldMs = 0L
    private var lastTpUpdateMs = 0L
    private val timelineInt = FloatArray(timelineMax) { -70f }
    private val timelineVocalWarn = ByteArray(timelineMax) // 0=ok, 1=buried(red glow), 2=loud(amber)
    private var timelineCount = 0
    private var lastTimelineMs = 0L
    private var timelineStrideMs = 150L // Auto-compresses when song grows longer

    private val periodRects = Array(6) { RectF() }
    // v8.1: Reusable per-frame geometry & cached shaders to cut Adreno 613 GC/allocation jank
    private val radarArcRect = RectF()
    private var cachedBgGrad: RadialGradient? = null
    private var cachedBgKey = ""
    private var cachedSweepGrad: SweepGradient? = null
    private var cachedSweepKey = ""
    private var cachedTlGrad: LinearGradient? = null
    private var cachedTlKey = ""
    private val lastTimelineRect = RectF()
    private val lastRadarCardRect = RectF()
    private val lastTimelineCardRect = RectF()
    private var timelinePrimary = false
    private var inspectTimelineFrac = -1f // 0..1 when user taps/drags timeline
    private val hideTimelineProbeRunnable = Runnable {
        if (inspectTimelineFrac >= 0f) {
            inspectTimelineFrac = -1f
            invalidate()
        }
    }
    private val scratchRect = RectF()
    private val radarPath = Path()
    private val radarFillPath = Path()
    private val tlShortPath = Path()
    private val tlFillPath = Path()
    private val tlMomPath = Path()
    private val tlXs = FloatArray(timelineMax)
    private val tlYs = FloatArray(timelineMax)
    private val tlMomYs = FloatArray(timelineMax)

    private val bgPaint = Paint().apply { color = Color.parseColor("#0D1117") }
    private val cardBgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#131922") }
    private val cardStrokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.5f
        color = Color.parseColor("#242E3D")
    }
    private val ringPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.4f
        color = Color.parseColor("#253042")
    }
    private val accentRingPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 3.0f
    }
    private val traceGlowPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 7.5f
        color = Color.parseColor("#333CE6B8")
        strokeJoin = Paint.Join.ROUND
        strokeCap = Paint.Cap.ROUND
    }
    private val tracePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.6f
        color = Color.parseColor("#3CE6B8")
        strokeJoin = Paint.Join.ROUND
        strokeCap = Paint.Cap.ROUND
    }
    private val sweepBeamPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
    }
    private val sweepLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.0f
        color = Color.parseColor("#CC5EEAD4")
    }
    private val lraBandPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.parseColor("#14F59E0B")
    }
    private val traceFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.parseColor("#2A3CE6B8")
    }
    private val dashedGreenPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.0f
        color = Color.parseColor("#38D989")
        pathEffect = DashPathEffect(floatArrayOf(10f, 8f), 0f)
    }
    private val dashedOrangePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.8f
        color = Color.parseColor("#F59E0B")
        pathEffect = DashPathEffect(floatArrayOf(10f, 8f), 0f)
    }
    private val momFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.parseColor("#1F38BDF8")
    }
    private val gridPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        strokeWidth = 1f
        color = Color.parseColor("#1E293B")
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.MONOSPACE
        color = Color.parseColor("#94A3B8")
    }
    private val valuePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
        color = Color.WHITE
    }
    private val pillPaint = Paint(Paint.ANTI_ALIAS_FLAG)

    fun resetHistory() {
        radarShortHist.fill(-70f)
        radarWriteIdx = 0
        radarFilled = 0
        timelineShort.fill(-70f)
        timelineMom.fill(-70f)
        timelineTp.fill(-90f)
        timelineVocalDelta.fill(0f)
        timelineVocalAct.fill(0)
        displayTpHold = -90f
        displayTpHoldMs = 0L
        lastTpUpdateMs = 0L
        timelineInt.fill(-70f)
        timelineVocalWarn.fill(0)
        inspectTimelineFrac = -1f
        timelineCount = 0
        timelineStrideMs = 150L
        lastRadarSampleMs = 0L
        lastTimelineMs = 0L
        invalidate()
    }

    fun update(m: MeterSnapshot, redraw: Boolean = true) {
        snap = m
        val now = System.currentTimeMillis()
        val hasSignal = m.shortTermLufs > -69f || m.momentaryLufs > -69f

        // 1. Polar radar sample
        val stepMs = max(80L, (periodsSec[selectedPeriodIdx] * 1000L) / radarCap)
        if (hasSignal && (now - lastRadarSampleMs >= stepMs)) {
            lastRadarSampleMs = now
            radarShortHist[radarWriteIdx] = m.shortTermLufs.coerceIn(-48f, 0f)
            radarWriteIdx = (radarWriteIdx + 1) % radarCap
            if (radarFilled < radarCap) radarFilled++
        }

        // 2. Full-song global loudness timeline (auto-downsamples as song grows)
        if (hasSignal && (now - lastTimelineMs >= timelineStrideMs)) {
            lastTimelineMs = now
            if (timelineCount >= timelineMax) {
                val half = timelineMax / 2
                for (i in 0 until half) {
                    timelineShort[i] = max(timelineShort[i * 2], timelineShort[i * 2 + 1])
                    timelineMom[i] = max(timelineMom[i * 2], timelineMom[i * 2 + 1])
                    timelineTp[i] = max(timelineTp[i * 2], timelineTp[i * 2 + 1])
                    timelineVocalDelta[i] = (timelineVocalDelta[i * 2] + timelineVocalDelta[i * 2 + 1]) * 0.5f
                    timelineVocalAct[i] = max(timelineVocalAct[i * 2].toInt(), timelineVocalAct[i * 2 + 1].toInt()).toByte()
                    timelineInt[i] = timelineInt[i * 2 + 1]
                    timelineVocalWarn[i] = if (timelineVocalWarn[i * 2] == 1.toByte() || timelineVocalWarn[i * 2 + 1] == 1.toByte()) 1 else 0
                }
                timelineCount = half
                timelineStrideMs *= 2L
            }
            timelineShort[timelineCount] = m.shortTermLufs.coerceIn(-38f, 0f)
            timelineMom[timelineCount] = m.momentaryLufs.coerceIn(-38f, 0f)
            timelineTp[timelineCount] = max(m.truePeakL, m.truePeakR).coerceIn(-48f, 6f)
            timelineVocalDelta[timelineCount] = m.vocalDeltaDb.coerceIn(-24f, 24f)
            timelineVocalAct[timelineCount] = if (m.vocalState == 2) 1 else 0
            timelineInt[timelineCount] = m.integratedLufs.coerceIn(-38f, 0f)
            timelineVocalWarn[timelineCount] = when {
                m.vocalState == 2 && m.vocalDeltaDb < -6.0f -> 1 // Vocal buried under backing -> red glow!
                m.vocalState == 2 && m.vocalDeltaDb > 5.5f -> 2  // Vocal noticeably loud
                else -> 0
            }
            timelineCount++
        }

        // Mastering-style TP peak hold (1.5s hold, gentle ~3 dB/s release) so TP is readable without jitter
        val tpNow = max(m.truePeakL, m.truePeakR)
        val dtTp = if (lastTpUpdateMs == 0L) 16f else (now - lastTpUpdateMs).toFloat().coerceIn(8f, 200f)
        lastTpUpdateMs = now
        if (tpNow >= displayTpHold) {
            displayTpHold = tpNow
            displayTpHoldMs = now
        } else if (now - displayTpHoldMs > 1500L) {
            displayTpHold = max(tpNow, displayTpHold - 0.003f * dtTp)
        }

        if (redraw) invalidate()
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                if (metricCardRects[4].contains(event.x, event.y)) {
                    showTpVocalTimeline = !showTpVocalTimeline
                    invalidate()
                    return true
                }
                for (i in 0..3) {
                    if (showTpVocalTimeline && metricCardRects[i].contains(event.x, event.y)) {
                        showTpVocalTimeline = false
                        invalidate()
                        return true
                    }
                }
                for (i in periodRects.indices) {
                    if (periodRects[i].contains(event.x, event.y)) {
                        selectedPeriodIdx = i
                        invalidate()
                        return true
                    }
                }
                if (width > height) {
                    if (!timelinePrimary && lastTimelineCardRect.contains(event.x, event.y)) {
                        timelinePrimary = true
                        inspectTimelineFrac = -1f
                        invalidate()
                        return true
                    }
                    if (timelinePrimary && lastRadarCardRect.contains(event.x, event.y)) {
                        timelinePrimary = false
                        inspectTimelineFrac = -1f
                        invalidate()
                        return true
                    }
                }
                if (lastTimelineRect.contains(event.x, event.y) && timelineCount > 1) {
                    removeCallbacks(hideTimelineProbeRunnable)
                    inspectTimelineFrac = ((event.x - lastTimelineRect.left) / max(1f, lastTimelineRect.width())).coerceIn(0f, 1f)
                    invalidate()
                    return true
                } else if (inspectTimelineFrac >= 0f) {
                    removeCallbacks(hideTimelineProbeRunnable)
                    inspectTimelineFrac = -1f
                    invalidate()
                    return true
                }
            }
            MotionEvent.ACTION_MOVE -> {
                if (inspectTimelineFrac >= 0f && lastTimelineRect.width() > 1f) {
                    removeCallbacks(hideTimelineProbeRunnable)
                    inspectTimelineFrac = ((event.x - lastTimelineRect.left) / max(1f, lastTimelineRect.width())).coerceIn(0f, 1f)
                    invalidate()
                    return true
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (inspectTimelineFrac >= 0f) {
                    removeCallbacks(hideTimelineProbeRunnable)
                    postDelayed(hideTimelineProbeRunnable, 2000L)
                    return true
                }
            }
        }
        return super.onTouchEvent(event)
    }

    private fun lufsToRadiusFrac(lufs: Float): Float {
        // Maps -36 -> 0.22, -23 -> 0.45, -18 -> 0.58, -14 -> 0.69, -6 -> 0.85, 0 -> 1.0
        val v = lufs.coerceIn(-36f, 0f)
        return 0.22f + ((v + 36f) / 36f) * 0.78f
    }

    private fun lufsToY(lufs: Float, top: Float, h: Float): Float {
        val v = lufs.coerceIn(-36f, 0f)
        return top + ((0f - v) / 36f) * h
    }

    override fun onDraw(canvas: Canvas) {
        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return
        drawAmbientBg(canvas, w, h, pal, bgPaint)

        val isLandscape = w > h
        if (isLandscape) {
            val pad = max(12f, h * 0.03f)
            if (!timelinePrimary) {
                val leftW = w * 0.38f
                val pillsH = max(34f, h * 0.11f)
                val radarCx = leftW * 0.5f
                val radarCy = (h - pillsH - pad) * 0.5f + pad * 0.3f
                val radarR = min(leftW * 0.43f, (h - pillsH - pad * 2f) * 0.46f)
                lastRadarCardRect.set(pad, pad, leftW, h - pad)
                drawFrostedCard(canvas, lastRadarCardRect, 16f, pal, cardBgPaint, cardStrokePaint)
                drawRadar(canvas, radarCx + pad * 0.35f, radarCy, radarR * 0.94f)
                drawPeriodPills(canvas, pad + 10f, h - pillsH - pad * 0.75f, leftW - pad - 20f, pillsH * 0.72f)

                val rightLeft = leftW + pad * 0.6f
                val rightW = w - rightLeft - pad
                val cardH = max(62f, min(86f, h * 0.20f))
                drawCompactMetricRow(canvas, rightLeft, pad, rightW, cardH)

                val tlTop = pad + cardH + pad * 0.8f
                val tlH = h - tlTop - pad
                lastTimelineCardRect.set(rightLeft, tlTop, rightLeft + rightW, tlTop + tlH)
                drawGlobalTimeline(canvas, rightLeft, tlTop, rightW, tlH)
            } else {
                // Swapped: Global Loudness Timeline on the large left pane, Radar + cards on the right
                val leftW = w * 0.62f
                val cardH = max(62f, min(86f, h * 0.20f))
                val rightLeft = leftW + pad * 0.6f
                val rightW = w - rightLeft - pad

                drawCompactMetricRow(canvas, rightLeft, pad, rightW, cardH)

                lastTimelineCardRect.set(pad, pad, leftW, h - pad)
                drawGlobalTimeline(canvas, pad, pad, leftW - pad, h - pad * 2f)

                val radarTop = pad + cardH + pad * 0.8f
                val radarH = h - radarTop - pad
                val pillsH = max(30f, min(38f, radarH * 0.14f))
                lastRadarCardRect.set(rightLeft, radarTop, w - pad, h - pad)
                drawFrostedCard(canvas, lastRadarCardRect, 16f, pal, cardBgPaint, cardStrokePaint)
                val radarR = min(rightW * 0.41f, (radarH - pillsH - pad) * 0.46f)
                drawRadar(canvas, lastRadarCardRect.centerX(), radarTop + (radarH - pillsH) * 0.5f, radarR)
                drawPeriodPills(canvas, rightLeft + 10f, h - pillsH - pad * 0.7f, rightW - 20f, pillsH * 0.78f)
            }
        } else {
            val pad = 16f
            val pillsH = 44f
            val radarH = h * 0.52f
            val radarR = min(w * 0.41f, (radarH - pillsH) * 0.46f)
            drawRadar(canvas, w * 0.5f, radarH * 0.47f, radarR)
            drawPeriodPills(canvas, pad, radarH - pillsH, w - pad * 2f, 34f)
            drawPortraitMetricStack(canvas, pad, radarH + 8f, w - pad * 2f, h - radarH - pad - 8f)
        }
    }

    private fun drawRadar(canvas: Canvas, cx: Float, cy: Float, maxR: Float) {
        // Subtle radial glow inside radar (v8.1 cached)
        val bgKey = "${cx.toInt()}_${cy.toInt()}_${maxR.toInt()}_${pal.isDark}"
        if (cachedBgGrad == null || cachedBgKey != bgKey) {
            cachedBgKey = bgKey
            cachedBgGrad = RadialGradient(
                cx, cy, maxR,
                intArrayOf(if (pal.isDark) Color.parseColor("#1B2738") else Color.parseColor("#55DCE4ED"), if (pal.isDark) Color.parseColor("#0B1018") else Color.parseColor("#3390A1B4")),
                floatArrayOf(0f, 1f),
                Shader.TileMode.CLAMP
            )
        }
        pillPaint.shader = cachedBgGrad
        canvas.drawCircle(cx, cy, maxR, pillPaint)
        pillPaint.shader = null

        // Radial spoke lines
        for (k in 0 until 8) {
            val ang = k * PI / 4.0
            canvas.drawLine(
                cx, cy,
                cx + (cos(ang) * maxR).toFloat(),
                cy + (sin(ang) * maxR).toFloat(),
                ringPaint
            )
        }

        // Stationary polar sweep radar: samples stay locked at their clock slot and the sweep needle rotates
        // clockwise, erasing a narrow sector right ahead of it so a full 360-deg history never creates a
        // counter-clockwise spinning illusion.
        if (radarFilled > 1) {
            val headIdx = (radarWriteIdx - 1 + radarCap) % radarCap
            val stepDeg = 360f / radarCap
            val headAngDeg = -90f + (headIdx.toFloat() / radarCap) * 360f
            val arcRect = radarArcRect
            radarPath.reset()
            var hasPrev = false
            var prevPx = 0f
            var prevPy = 0f

            // Seamless phosphor persistence: oldest history fades smoothly down to 0 right as the
            // live sweep needle arrives, with NO hard blank wedge ahead of the needle.
            for (k in 0 until radarFilled) {
                val ageSlots = radarFilled - 1 - k
                val idx = (headIdx - ageSlots + radarCap) % radarCap
                val lv = radarShortHist[idx]
                val r = lufsToRadiusFrac(lv) * maxR
                val angDeg = -90f + (idx.toFloat() / radarCap) * 360f
                val age = (ageSlots.toFloat() / max(1, radarCap - 1)).coerceIn(0f, 1f)
                val rem = 1f - age
                val fade = (rem * rem * 0.72f + rem * 0.28f).coerceIn(0f, 1f)
                val alpha = (116f * fade).toInt().coerceIn(0, 120)
                if (alpha <= 1) {
                    hasPrev = false
                    continue
                }
                val wedgeColor = when {
                    lv > -6f -> Color.argb(alpha, 239, 68, 68)
                    lv > -14f -> Color.argb(alpha, 245, 158, 11)
                    else -> Color.argb(alpha, 52, 211, 153)
                }
                sweepBeamPaint.shader = null
                sweepBeamPaint.color = wedgeColor
                arcRect.set(cx - r, cy - r, cx + r, cy + r)
                canvas.drawArc(arcRect, angDeg - stepDeg * 0.55f, stepDeg * 1.15f, true, sweepBeamPaint)

                val rad = Math.toRadians(angDeg.toDouble())
                val px = cx + (cos(rad) * r).toFloat()
                val py = cy + (sin(rad) * r).toFloat()
                if (hasPrev) {
                    // Fresh head line is bright & glowing; older trail dissolves smoothly to 0 before needle
                    val lineAlpha = (250f * fade * fade).toInt().coerceIn(0, 255)
                    tracePaint.color = Color.argb(lineAlpha, 60, 230, 184)
                    if (fade > 0.52f) {
                        val glowAlpha = ((fade - 0.52f) / 0.48f * 78f).toInt().coerceIn(0, 82)
                        traceGlowPaint.color = Color.argb(glowAlpha, 60, 230, 184)
                        canvas.drawLine(prevPx, prevPy, px, py, traceGlowPaint)
                    }
                    canvas.drawLine(prevPx, prevPy, px, py, tracePaint)
                }
                prevPx = px
                prevPy = py
                hasPrev = true
            }
            tracePaint.color = Color.parseColor("#3CE6B8")
            traceGlowPaint.color = Color.parseColor("#333CE6B8")

            // Smooth radiating sweep beam trailing behind the rotating clock needle (v8.1 cached)
            val sweepKey = "${cx.toInt()}_${cy.toInt()}"
            if (cachedSweepGrad == null || cachedSweepKey != sweepKey) {
                cachedSweepKey = sweepKey
                cachedSweepGrad = SweepGradient(
                    cx, cy,
                    intArrayOf(Color.TRANSPARENT, Color.parseColor("#003CE6B8"), Color.parseColor("#3D3CE6B8")),
                    floatArrayOf(0f, 0.82f, 1f)
                )
            }
            sweepBeamPaint.shader = cachedSweepGrad
            canvas.save()
            canvas.rotate(headAngDeg, cx, cy)
            canvas.drawCircle(cx, cy, maxR, sweepBeamPaint)
            canvas.restore()
            sweepBeamPaint.shader = null

            val headRad = Math.toRadians(headAngDeg.toDouble())
            val headX = cx + (cos(headRad) * maxR).toFloat()
            val headY = cy + (sin(headRad) * maxR).toFloat()
            canvas.drawLine(cx, cy, headX, headY, sweepLinePaint)
            val headLv = radarShortHist[headIdx]
            val headR = lufsToRadiusFrac(headLv) * maxR
            val dotX = cx + (cos(headRad) * headR).toFloat()
            val dotY = cy + (sin(headRad) * headR).toFloat()
            textPaint.style = Paint.Style.FILL
            textPaint.color = Color.argb(90, 60, 230, 184)
            canvas.drawCircle(dotX, dotY, 7f, textPaint)
            textPaint.color = pal.teal
            canvas.drawCircle(dotX, dotY, 3.2f, textPaint)
        }

        // Concentric rings
        val levels = arrayOf(
            -36f to "#334155",
            -23f to "#334155",
            -18f to "#475569",
            -14f to "#34D399",
            -6f to "#F59E0B",
            0f to "#EF4444"
        )
        textPaint.textSize = max(13f, maxR * 0.085f)
        textPaint.textAlign = Paint.Align.CENTER
        for ((lv, col) in levels) {
            val r = lufsToRadiusFrac(lv) * maxR
            accentRingPaint.color = Color.parseColor(col)
            accentRingPaint.strokeWidth = when (lv) {
                -14f -> 3.0f
                -6f, 0f -> 2.1f
                else -> 1.1f
            }
            canvas.drawCircle(cx, cy, r, accentRingPaint)
            val label = if (lv == 0f) "0" else "${lv.toInt()}"
            textPaint.color = if (lv == -14f || lv == -6f || lv == 0f) Color.parseColor(col) else Color.parseColor("#94A3B8")
            canvas.drawText(label, cx, cy - r + textPaint.textSize * 0.42f, textPaint)
        }
    }

    private fun drawPeriodPills(canvas: Canvas, left: Float, top: Float, width: Float, h: Float) {
        val gap = 6f
        val pillW = (width - gap * (periodLabels.size - 1)) / periodLabels.size
        textPaint.textSize = max(12f, h * 0.40f)
        textPaint.textAlign = Paint.Align.CENTER
        val fm = textPaint.fontMetrics
        val baseline = top + h * 0.5f - (fm.ascent + fm.descent) * 0.5f
        for (i in periodLabels.indices) {
            val x = left + i * (pillW + gap)
            periodRects[i].set(x, top, x + pillW, top + h)
            val sel = (i == selectedPeriodIdx)
            pillPaint.color = if (sel) pal.pillSelBg else pal.pillBg
            canvas.drawRoundRect(periodRects[i], h * 0.5f, h * 0.5f, pillPaint)
            cardStrokePaint.color = Color.parseColor(if (sel) "#34D399" else "#263142")
            canvas.drawRoundRect(periodRects[i], h * 0.5f, h * 0.5f, cardStrokePaint)
            textPaint.color = if (sel) pal.emerald else pal.textMuted
            canvas.drawText(periodLabels[i], x + pillW * 0.5f, baseline, textPaint)
        }
    }

    private fun fmtLufs(v: Float): String = if (v <= -69f) "--.-" else String.format(Locale.US, "%.1f", v)
    private fun fmtTp(v: Float): String = if (v <= -85f) "-∞" else String.format(Locale.US, "%.1f", v)

    private var smoothDensity = 0.5f
    private var activeBenchmark: YearlyLoudnessBenchmark = YEARLY_LOUDNESS_BENCHMARKS.last()

    fun setBenchmarkYear(year: Int) {
        val found = YEARLY_LOUDNESS_BENCHMARKS.firstOrNull { it.year == year } ?: return
        if (activeBenchmark.year != found.year) {
            activeBenchmark = found
            invalidate()
        }
    }

    // Real-song spectral fullness / arrangement density (0 = sparse/minimal, 1 = dense/full wall of sound)
    private fun updateArrangementDensity(): Float {
        var maxBand = -90f
        for (b in snap.spectrumAvg) {
            if (b > maxBand) maxBand = b
        }
        if (maxBand <= -70f) return smoothDensity
        var active = 0
        val floorDb = maxBand - 22f
        for (b in snap.spectrumAvg) {
            if (b >= floorDb) active++
        }
        val inst = (active.toFloat() / snap.spectrumAvg.size.coerceAtLeast(1)).coerceIn(0f, 1f)
        smoothDensity += (inst - smoothDensity) * 0.08f
        return smoothDensity
    }

    // Real-song adaptive loudness evaluation:
    // Shifts sweet-spot windows based on actual arrangement density (sparse / balanced / dense)
    // so competitive -6 / -3 LUFS masters & open acoustic/R&B tracks are judged in context instead of one frozen rule.
    // Returns Pair(state, arrow): 0=silent/neutral, 1=in-range (green), -1=too low (red ↑), 2=too high (red ↓)
    private fun evalPopTarget(index: Int, value: Float): Pair<Int, String> {
        val active = when (index) {
            4 -> value > -85f
            3 -> snap.integratedLufs > -69f
            else -> value > -69f
        }
        if (!active) return 0 to ""
        val d = smoothDensity
        val r = when {
            d > 0.62f -> activeBenchmark.dense
            d < 0.34f -> activeBenchmark.sparse
            else -> activeBenchmark.balanced
        }
        val (lo, hi) = when (index) {
            0 -> r.mLo to r.mHi
            1 -> r.sLo to r.sHi
            2 -> r.iLo to r.iHi
            3 -> r.lraLo to r.lraHi
            else -> return if (value > activeBenchmark.tpCeilingDb) 2 to "↓" else 1 to ""
        }
        return when {
            value < lo -> -1 to "↑"
            value > hi -> 2 to "↓"
            else -> 1 to ""
        }
    }

    private fun drawCompactMetricRow(canvas: Canvas, left: Float, top: Float, totalW: Float, h: Float) {
        updateArrangementDensity()
        val tpMax = if (displayTpHold > -89f) displayTpHold else max(snap.truePeakL, snap.truePeakR)
        val rawVals = floatArrayOf(snap.momentaryLufs, snap.shortTermLufs, snap.integratedLufs, snap.lraLu, tpMax)
        val labels = arrayOf("M", "S", "I", "LRA", "TP")
        val valStrs = arrayOf(
            fmtLufs(snap.momentaryLufs),
            fmtLufs(snap.shortTermLufs),
            fmtLufs(snap.integratedLufs),
            String.format(Locale.US, "%.1f", snap.lraLu),
            fmtTp(tpMax)
        )
        val units = arrayOf("LUFS", "LUFS", "LUFS", "LU", "dBTP")
        val gap = 8f
        val cardW = (totalW - gap * (labels.size - 1)) / labels.size
        for (i in labels.indices) {
            val (state, arrow) = evalPopTarget(i, rawVals[i])
            val x = left + i * (cardW + gap)
            scratchRect.set(x, top, x + cardW, top + h)
            metricCardRects[i].set(scratchRect)
            if (i == 4) tpCardRect.set(scratchRect)
            val cardOverride = when (state) {
                1 -> if (pal.isDark) Color.parseColor("#D40F2622") else Color.parseColor("#A499C9BC")
                -1, 2 -> if (pal.isDark) Color.parseColor("#D42A1517") else Color.parseColor("#A4C9A1A1")
                else -> null
            }
            drawFrostedCard(canvas, scratchRect, 16f, pal, cardBgPaint, cardStrokePaint, cardOverride)

            // Top accent line reflecting real-world pop target status
            if (state != 0) {
                pillPaint.color = if (state == 1) pal.emerald else pal.red
                canvas.drawRoundRect(x + 12f, top, x + cardW - 12f, top + 4f, 2f, 2f, pillPaint)
            }
            if (i == 4 && showTpVocalTimeline) {
                cardStrokePaint.color = pal.teal
                cardStrokePaint.strokeWidth = 2.6f
                canvas.drawRoundRect(scratchRect, 16f, 16f, cardStrokePaint)
                cardStrokePaint.strokeWidth = 1.2f
            }

            textPaint.textAlign = Paint.Align.LEFT
            textPaint.textSize = max(12f, h * 0.20f)
            textPaint.color = pal.textMuted
            canvas.drawText(labels[i], x + 12f, top + h * 0.34f, textPaint)

            val valueColor = when (state) {
                1 -> pal.emerald
                -1, 2 -> pal.red
                else -> pal.textPrimary
            }
            valuePaint.textAlign = Paint.Align.LEFT
            valuePaint.textSize = max(18f, min(28f, cardW * 0.21f))
            valuePaint.color = valueColor
            val valStr = valStrs[i]
            canvas.drawText(valStr, x + 12f, top + h * 0.78f, valuePaint)

            val vw = valuePaint.measureText(valStr)
            textPaint.textSize = max(10.5f, h * 0.15f)
            textPaint.color = pal.textMuted
            canvas.drawText(units[i], x + 15f + vw, top + h * 0.77f, textPaint)

            // Red directional arrow on the right when out of range (↑ too low, ↓ too high)
            if (arrow.isNotEmpty()) {
                valuePaint.textAlign = Paint.Align.RIGHT
                valuePaint.textSize = max(16f, min(26f, h * 0.36f))
                valuePaint.color = pal.red
                canvas.drawText(arrow, x + cardW - 10f, top + h * 0.56f, valuePaint)
            }
        }
    }

    private fun drawTpVocalTimeline(canvas: Canvas, left: Float, top: Float, totalW: Float, totalH: Float) {
        scratchRect.set(left, top, left + totalW, top + totalH)
        drawFrostedCard(canvas, scratchRect, 16f, pal, cardBgPaint, cardStrokePaint)
        val innerL = left + 48f
        val innerR = left + totalW - 14f
        val innerT = top + 28f
        val innerB = top + totalH - 22f
        val innerW = max(1f, innerR - innerL)
        val innerH = max(1f, innerB - innerT)

        // Header & legend
        textPaint.textAlign = Paint.Align.LEFT
        textPaint.textSize = 11.5f
        textPaint.color = pal.teal
        canvas.drawText("TP / 人声平衡全曲测算图", innerL, top + 18f, textPaint)
        textPaint.textAlign = Paint.Align.RIGHT
        textPaint.textSize = 10f
        textPaint.color = Color.parseColor("#38BDF8")
        canvas.drawText("■ 人声偏弱", innerR - 134f, top + 18f, textPaint)
        textPaint.color = pal.emerald
        canvas.drawText("■ 均衡", innerR - 74f, top + 18f, textPaint)
        textPaint.color = pal.red
        canvas.drawText("■ 偏大", innerR, top + 18f, textPaint)

        // Horizontal dBTP grid (0, -1 ceil, -6, -12, -24)
        fun tpToY(db: Float): Float = innerT + ((2f - db.coerceIn(-36f, 2f)) / 38f) * innerH
        val gridLevels = floatArrayOf(0f, -1f, -6f, -12f, -24f, -36f)
        for (gl in gridLevels) {
            val y = tpToY(gl)
            gridPaint.color = if (gl == -1f) Color.argb(170, 239, 68, 68) else pal.grid
            gridPaint.strokeWidth = if (gl == -1f) 1.5f else 1f
            canvas.drawLine(innerL, y, innerR, y, gridPaint)
            textPaint.textAlign = Paint.Align.RIGHT
            textPaint.textSize = 9.5f
            textPaint.color = if (gl == -1f) pal.red else pal.textMuted
            val lbl = if (gl == -1f) "-1 TP" else String.format(Locale.US, "%.0f", gl)
            canvas.drawText(lbl, innerL - 6f, y + 3.5f, textPaint)
        }

        if (timelineCount > 1) {
            val stepW = innerW / max(1, timelineCount - 1)
            // Vocal balance background bands (where vocal is actively detected)
            for (i in 0 until timelineCount) {
                if (timelineVocalAct[i] != 1.toByte()) continue
                val vd = timelineVocalDelta[i]
                val bandColor = when {
                    vd < -6.0f -> Color.argb(66, 56, 189, 248)  // Vocal too quiet (blue)
                    vd > 5.5f -> Color.argb(72, 239, 68, 68)    // Vocal too loud (red)
                    else -> Color.argb(40, 52, 211, 153)        // Balanced (green)
                }
                pillPaint.color = bandColor
                val bx = innerL + i * stepW
                canvas.drawRect(bx - stepW * 0.55f, innerT, bx + stepW * 0.55f, innerB, pillPaint)
            }
            // True peak line trace
            radarPath.reset()
            for (i in 0 until timelineCount) {
                val x = innerL + i * stepW
                val y = tpToY(timelineTp[i])
                if (i == 0) radarPath.moveTo(x, y) else radarPath.lineTo(x, y)
            }
            tracePaint.color = pal.teal
            tracePaint.strokeWidth = 2.0f
            canvas.drawPath(radarPath, tracePaint)
        } else {
            textPaint.textAlign = Paint.Align.CENTER
            textPaint.textSize = 11.5f
            textPaint.color = pal.textMuted
            canvas.drawText("播放音乐后自动记录全曲 TP 与人声偏弱 / 偏大区间", innerL + innerW * 0.5f, innerT + innerH * 0.5f, textPaint)
        }
        textPaint.textAlign = Paint.Align.LEFT
        textPaint.textSize = 9.5f
        textPaint.color = pal.textMuted
        canvas.drawText("再次点击 TP 卡片或任一响度卡片返回 LUFS 全曲图", innerL, top + totalH - 6f, textPaint)
    }

    private fun drawGlobalTimeline(canvas: Canvas, left: Float, top: Float, totalW: Float, totalH: Float) {
        if (showTpVocalTimeline) {
            drawTpVocalTimeline(canvas, left, top, totalW, totalH)
            return
        }
        scratchRect.set(left, top, left + totalW, top + totalH)
        drawFrostedCard(canvas, scratchRect, 16f, pal, cardBgPaint, cardStrokePaint)

        val innerL = left + 46f
        val innerR = left + totalW - 16f
        val innerT = top + 18f
        val innerB = top + totalH - 18f
        val innerW = max(1f, innerR - innerL)
        val innerH = max(1f, innerB - innerT)
        lastTimelineRect.set(innerL, innerT, innerR, innerB)

        val ticks = floatArrayOf(0f, -3f, -6f, -14f, -18f, -23f, -36f)
        textPaint.textAlign = Paint.Align.RIGHT
        textPaint.textSize = 14f
        val fm = textPaint.fontMetrics
        for (lv in ticks) {
            val y = lufsToY(lv, innerT, innerH)
            if (lv == -14f) {
                canvas.drawLine(innerL, y, innerR, y, dashedGreenPaint)
                textPaint.color = Color.parseColor("#34D399")
            } else {
                canvas.drawLine(innerL, y, innerR, y, gridPaint)
                textPaint.color = Color.parseColor("#64748B")
            }
            val label = if (lv == 0f) "0" else "${lv.toInt()}"
            canvas.drawText(label, innerL - 10f, y - (fm.ascent + fm.descent) * 0.5f, textPaint)
        }

        // Subtle vertical time guide lines
        for (k in 1..4) {
            val gx = innerL + (k / 5f) * innerW
            canvas.drawLine(gx, innerT, gx, innerB, gridPaint)
        }

        // Two dashed LRA range lines expressing the song's dynamic range (Integrated +/- LRA/2)
        if (snap.integratedLufs > -69f) {
            val halfLra = max(0.5f, snap.lraLu * 0.5f)
            val lraTop = lufsToY(snap.integratedLufs + halfLra, innerT, innerH)
            val lraBot = lufsToY(snap.integratedLufs - halfLra, innerT, innerH)
            canvas.drawRect(innerL, min(lraTop, lraBot), innerR, max(lraTop, lraBot), lraBandPaint)
            canvas.drawLine(innerL, lraTop, innerR, lraTop, dashedOrangePaint)
            canvas.drawLine(innerL, lraBot, innerR, lraBot, dashedOrangePaint)
            textPaint.textAlign = Paint.Align.RIGHT
            textPaint.textSize = 11f
            textPaint.color = Color.parseColor("#FBBF24")
            canvas.drawText(String.format(Locale.US, "LRA %.1f LU", snap.lraLu), innerR - 4f, min(lraTop, lraBot) - 5f, textPaint)
        }
        // Compact Vocal Blend badge when auto-detected vocal track(s) report loudness
        if (snap.vocalState > 0) {
            val (badge, col) = when {
                snap.vocalState == 2 && snap.vocalDeltaDb < -6.0f -> String.format(Locale.US, "人声偏弱 %+.1f dB", snap.vocalDeltaDb) to pal.red
                snap.vocalState == 2 && snap.vocalDeltaDb > 5.5f -> String.format(Locale.US, "人声偏大 %+.1f dB", snap.vocalDeltaDb) to pal.amber
                snap.vocalState == 2 -> String.format(Locale.US, "人声均衡 %+.1f dB", snap.vocalDeltaDb) to pal.emerald
                else -> "人声待机" to pal.textMuted
            }
            textPaint.textAlign = Paint.Align.LEFT
            textPaint.textSize = 12f
            textPaint.color = col
            canvas.drawText(badge, innerL + 6f, innerT + 14f, textPaint)
        }
        // Live real-song context audit: spectral arrangement density + PLR (Peak-to-Loudness Ratio)
        if (snap.integratedLufs > -69f) {
            val tpMax = max(snap.truePeakL, snap.truePeakR)
            val plr = (tpMax - snap.integratedLufs).coerceAtLeast(0f)
            val densityLabel = when {
                smoothDensity > 0.62f -> "满编"
                smoothDensity < 0.34f -> "稀疏"
                else -> "均衡"
            }
            val pct = (smoothDensity * 100f).toInt().coerceIn(0, 100)
            textPaint.textAlign = Paint.Align.RIGHT
            textPaint.textSize = 11.5f
            textPaint.color = if (plr < 4.5f) pal.red else pal.textMuted
            canvas.drawText(String.format(Locale.US, "%s · %s %d%% · PLR %.1f dB", activeBenchmark.label, densityLabel, pct, plr), innerR - 4f, innerT + 14f, textPaint)
        }

        // Full-song left-to-right curves
        if (timelineCount > 1) {
            val denom = max(60, timelineCount - 1).toFloat()
            for (i in 0 until timelineCount) {
                tlXs[i] = innerL + (i / denom) * innerW
                tlYs[i] = lufsToY(timelineShort[i], innerT, innerH)
                tlMomYs[i] = lufsToY(timelineMom[i], innerT, innerH)
            }
            canvas.save()
            canvas.clipRect(innerL, innerT, innerR, innerB)
            buildSmoothPath(tlXs, tlMomYs, timelineCount, tlMomPath, tlFillPath, innerB)
            canvas.drawPath(tlFillPath, momFillPaint)

            buildSmoothPath(tlXs, tlYs, timelineCount, tlShortPath, tlFillPath, innerB)
            val tlKey = "${innerT.toInt()}_${innerB.toInt()}"
            if (cachedTlGrad == null || cachedTlKey != tlKey) {
                cachedTlKey = tlKey
                cachedTlGrad = LinearGradient(
                    0f, innerT, 0f, innerB,
                    intArrayOf(Color.parseColor("#443CE6B8"), Color.parseColor("#040D1117")),
                    floatArrayOf(0f, 1f),
                    Shader.TileMode.CLAMP
                )
            }
            traceFillPaint.shader = cachedTlGrad
            canvas.drawPath(tlFillPath, traceFillPaint)
            traceFillPaint.shader = null
            canvas.drawPath(tlShortPath, traceGlowPaint)
            canvas.drawPath(tlShortPath, tracePaint)
            // Overlay red-glow warning segments wherever vocal is actively singing but buried below backing
            val prevGlowCol = traceGlowPaint.color
            val prevLineCol = tracePaint.color
            for (i in 0 until timelineCount - 1) {
                val warn = timelineVocalWarn[i] == 1.toByte() || timelineVocalWarn[i + 1] == 1.toByte()
                if (warn) {
                    traceGlowPaint.color = Color.argb(110, 248, 113, 113)
                    tracePaint.color = pal.red
                    canvas.drawLine(tlXs[i], tlYs[i], tlXs[i + 1], tlYs[i + 1], traceGlowPaint)
                    canvas.drawLine(tlXs[i], tlYs[i], tlXs[i + 1], tlYs[i + 1], tracePaint)
                }
            }
            traceGlowPaint.color = prevGlowCol
            tracePaint.color = prevLineCol
            canvas.restore()
            // Touch crosshair inspector readout on Global Loudness Timeline
            if (inspectTimelineFrac >= 0f) {
                val idx = ((inspectTimelineFrac * max(60, timelineCount - 1)).toInt()).coerceIn(0, timelineCount - 1)
                val cx = tlXs[idx]
                val cy = tlYs[idx]
                canvas.drawLine(cx, innerT, cx, innerB, zeroLineOrGrid(pal))
                pillPaint.color = pal.tealGlow
                canvas.drawCircle(cx, cy, 10f, pillPaint)
                pillPaint.color = pal.teal
                canvas.drawCircle(cx, cy, 4.5f, pillPaint)
                val sVal = timelineShort[idx]
                val mVal = timelineMom[idx]
                val tip = String.format(Locale.US, "S %.1f  M %.1f LUFS", sVal, mVal)
                textPaint.textSize = 12f
                val tw = textPaint.measureText(tip) + 18f
                val bx = (cx - tw * 0.5f).coerceIn(innerL + 2f, innerR - tw - 2f)
                val by = max(innerT + 4f, cy - 34f)
                val tipRect = RectF(bx, by, bx + tw, by + 24f)
                drawFrostedCard(canvas, tipRect, 8f, pal, cardBgPaint, cardStrokePaint)
                textPaint.textAlign = Paint.Align.CENTER
                textPaint.color = pal.textPrimary
                canvas.drawText(tip, bx + tw * 0.5f, by + 16f, textPaint)
            }
        } else {
            textPaint.textAlign = Paint.Align.CENTER
            textPaint.textSize = 15f
            textPaint.color = pal.textMuted
            canvas.drawText("播放音频后显示全局响度走向", innerL + innerW * 0.5f, innerT + innerH * 0.5f, textPaint)
        }
    }

    private fun drawPortraitMetricStack(canvas: Canvas, left: Float, top: Float, width: Float, totalH: Float) {
        updateArrangementDensity()
        val tpMax = max(snap.truePeakL, snap.truePeakR)
        val rawVals = floatArrayOf(snap.momentaryLufs, snap.shortTermLufs, snap.integratedLufs, snap.lraLu, tpMax)
        val labels = arrayOf("MOMENTARY", "SHORT-TERM", "INTEGRATED", "RANGE (LRA)", "TRUE PEAK L/R")
        val valStrs = arrayOf(
            "${fmtLufs(snap.momentaryLufs)} LUFS",
            "${fmtLufs(snap.shortTermLufs)} LUFS",
            "${fmtLufs(snap.integratedLufs)} LUFS",
            String.format(Locale.US, "%.1f LU", snap.lraLu),
            "${fmtTp(snap.truePeakL)} / ${fmtTp(snap.truePeakR)} dBTP"
        )
        val gap = 8f
        val rowH = (totalH - gap * (labels.size - 1)) / labels.size
        for (i in labels.indices) {
            val (state, arrow) = evalPopTarget(i, rawVals[i])
            val y = top + i * (rowH + gap)
            scratchRect.set(left, y, left + width, y + rowH)
            val cardOverride = when (state) {
                1 -> if (pal.isDark) Color.parseColor("#D40F2622") else Color.parseColor("#A499C9BC")
                -1, 2 -> if (pal.isDark) Color.parseColor("#D42A1517") else Color.parseColor("#A4C9A1A1")
                else -> null
            }
            drawFrostedCard(canvas, scratchRect, 12f, pal, cardBgPaint, cardStrokePaint, cardOverride)

            textPaint.textAlign = Paint.Align.LEFT
            textPaint.textSize = min(16f, rowH * 0.28f)
            textPaint.color = pal.textMuted
            val fmL = textPaint.fontMetrics
            canvas.drawText(labels[i], left + 18f, y + rowH * 0.5f - (fmL.ascent + fmL.descent) * 0.5f, textPaint)

            val valueColor = when (state) {
                1 -> pal.emerald
                -1, 2 -> pal.red
                else -> pal.textPrimary
            }
            valuePaint.textAlign = Paint.Align.RIGHT
            valuePaint.textSize = min(22f, rowH * 0.36f)
            valuePaint.color = valueColor
            val fmR = valuePaint.fontMetrics
            val disp = if (arrow.isNotEmpty()) "${valStrs[i]} $arrow" else valStrs[i]
            canvas.drawText(disp, left + width - 18f, y + rowH * 0.5f - (fmR.ascent + fmR.descent) * 0.5f, valuePaint)
        }
    }
}

/**
 * View 2: Modern Studio Spectrum & Phase Analyzer.
 * Landscape layout:
 * - Left (~62%, full height): Tall log spectrum (16 Hz..16k Hz + blank headroom, NO "20k" label), smooth cubic curves.
 * - Middle-right (~28%): Top = Phase Correlation History (+1/0/-1, red anti-phase warning); Bottom = Phase Fan vectorscope.
 * - Far-right (~10%, full height): Segmented vertical L / M / R level meter bars.
 */
class PazAnalyzerView(context: Context) : View(context) {
    private var isDarkMode = true
    private var pal = meterPalette(true)
    fun setDarkMode(dark: Boolean) {
        if (isDarkMode == dark) return
        isDarkMode = dark
        pal = meterPalette(dark)
        gridPaint.color = pal.grid
        zeroLinePaint.color = pal.zeroLine
        avgLinePaint.color = if (dark) Color.parseColor("#FFEE44") else pal.teal
        peakLinePaint.color = pal.amber
        textPaint.color = pal.textMuted
        invalidate()
    }
    private var snap = MeterSnapshot()
    private val localAvg = FloatArray(64) { -90f }
    private val localPeak = FloatArray(64) { -90f }
    private val localPhaseAvg = FloatArray(64) { -90f }
    private val localPhasePeak = FloatArray(64) { -90f }

    // Scrolling Phase Correlation history (+1 .. -1) + DMG Phase Spectrum (LR) persistence trail
    private val corrCap = 180
    private val corrHist = FloatArray(corrCap) { 1f }
    private var corrCount = 0
    private var lastCorrMs = 0L
    private val dmgTrailCap = 14
    private val dmgTrail = Array(dmgTrailCap) { FloatArray(64) }
    private var dmgTrailHead = 0
    private var dmgTrailCount = 0
    private var dmgLastCorr = 1f
    private var dmgLastValid = false
    private val dmgSmoothBins = FloatArray(64)
    private var dmgSmoothCorr = 1f
    private var mainPanel = 0 // 0=Spectrum/Waterfall, 1=DMG Phase Spectrum, 2=Phase Fan
    private val lastSpecRect = RectF()
    private val lastCorrRect = RectF()
    private val lastFanRect = RectF()
    private val dmgColors = IntArray(63) { i ->
        val t = i / 62f
        when {
            t < 0.12f -> lerpColor(Color.parseColor("#D946EF"), Color.parseColor("#EF4444"), t / 0.12f)
            t < 0.25f -> lerpColor(Color.parseColor("#EF4444"), Color.parseColor("#F59E0B"), (t - 0.12f) / 0.13f)
            t < 0.40f -> lerpColor(Color.parseColor("#F59E0B"), Color.parseColor("#EAB308"), (t - 0.25f) / 0.15f)
            t < 0.56f -> lerpColor(Color.parseColor("#EAB308"), Color.parseColor("#22C55E"), (t - 0.40f) / 0.16f)
            t < 0.72f -> lerpColor(Color.parseColor("#22C55E"), Color.parseColor("#14B8A6"), (t - 0.56f) / 0.16f)
            t < 0.87f -> lerpColor(Color.parseColor("#14B8A6"), Color.parseColor("#3B82F6"), (t - 0.72f) / 0.15f)
            else      -> lerpColor(Color.parseColor("#3B82F6"), Color.parseColor("#8B5CF6"), (t - 0.87f) / 0.13f)
        }
    }
    private fun lerpColor(c0: Int, c1: Int, t: Float): Int {
        val f = t.coerceIn(0f, 1f)
        val r = (Color.red(c0) + (Color.red(c1) - Color.red(c0)) * f).toInt()
        val g = (Color.green(c0) + (Color.green(c1) - Color.green(c0)) * f).toInt()
        val b = (Color.blue(c0) + (Color.blue(c1) - Color.blue(c0)) * f).toInt()
        return Color.rgb(r, g, b)
    }
    private var lastSpecUpdateMs = 0L

    // Menu-driven toggles (no big button grid cluttering the canvas!)
    private var lfResHigh = true
    private var weightA = false
    private var freeze = false
    private var showMax = true
    private var peakHold = true
    private var detectPeak = true
    private var fastResponse = true

    private var zoomScale = 1f
    private var inspectSpecFrac = -1f // 0..1 across spectrum width
    private var lastTapMs = 0L
    private var prevPinchDist = 0f

    private val avgXs = FloatArray(64)
    private val avgYs = FloatArray(64)
    private val peakYs = FloatArray(64)
    private val corrXs = FloatArray(corrCap)
    private val corrYs = FloatArray(corrCap)

    private val avgPath = Path()
    private val avgFillPath = Path()
    private val maxPath = Path()
    private val corrPosPath = Path()
    private val corrNegFillPath = Path()
    private val cardRect = RectF()
    private val innerRect = RectF()

    private val bgPaint = Paint().apply { color = Color.parseColor("#0D1117") }
    private val panelBgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#131922") }
    private val panelBorderPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.4f
        color = Color.parseColor("#242E3D")
    }
    private val gridPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        strokeWidth = 1f
        color = Color.parseColor("#1E293B")
    }
    private val zeroLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        strokeWidth = 1.6f
        color = Color.parseColor("#475569")
    }
    private val avgLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.4f
        color = Color.parseColor("#FFEE44")
        strokeJoin = Paint.Join.ROUND
    }
    private val peakLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.8f
        color = Color.parseColor("#FF8822")
        strokeJoin = Paint.Join.ROUND
    }
    private val rainbowFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private var lastRainbowL = -1f
    private var lastRainbowR = -1f
    private val corrLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.2f
        strokeJoin = Paint.Join.ROUND
    }
    private val corrNegFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.parseColor("#66EF4444")
    }
    private val corrPosFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.parseColor("#3322C55E")
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.MONOSPACE
        color = Color.parseColor("#94A3B8")
    }
    private val barPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val fanArcPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.2f
        color = Color.parseColor("#25344A")
    }
    private val fanTracePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.0f
        color = Color.parseColor("#38BDF8")
    }

    fun clearMemory() {
        localPeak.fill(-90f)
        localPhasePeak.fill(-90f)
        corrHist.fill(1f)
        corrCount = 0
        lastCorrMs = 0L
        for (k in 0 until dmgTrailCap) dmgTrail[k].fill(0f)
        dmgTrailHead = 0
        dmgTrailCount = 0
        dmgLastCorr = 1f
        dmgLastValid = false
        for (c in specHist) c.fill(-90f)
        specHistWrite = 0
        specHistFilled = 0
        dmgSmoothBins.fill(0f)
        dmgSmoothCorr = 1f
        specPixels?.fill(Color.parseColor("#131922"))
        specBitmap?.eraseColor(Color.parseColor("#131922"))
        invalidate()
    }

    private var rmsMode = false
    private var spectrogramMode = false
    private val specHistCols = 520
    private val specBmpH = 384
    private val specHist = Array(specHistCols) { FloatArray(64) { -90f } }
    private var specHistWrite = 0
    private var specHistFilled = 0
    private var lastSpecHistMs = 0L
    private var specBitmap: Bitmap? = null
    private var specPixels: IntArray? = null
    private val specColBuf = IntArray(specBmpH)
    private val specBmpPaint = Paint(Paint.DITHER_FLAG)
    private val specSrcRect = Rect(0, 0, specHistCols, specBmpH)
    private val hideProbeRunnable = Runnable {
        if (inspectSpecFrac >= 0f) {
            inspectSpecFrac = -1f
            invalidate()
        }
    }

    fun getOptionLabels(): List<Pair<String, Boolean>> = listOf(
        "高分辨率低频 (LF res)" to lfResHigh,
        "A 计权 (Weight)" to weightA,
        "冻结画面 (Freeze)" to freeze,
        "显示峰值记忆 (Show Max)" to showMax,
        "峰值保持 (Peak Hold)" to peakHold,
        "峰值检测 (Detect)" to detectPeak,
        "快速响应 (Response)" to fastResponse,
        "RMS 平滑频谱" to rmsMode,
        "语谱图检测 (Waterfall)" to spectrogramMode
    )

    fun toggleOption(idx: Int) {
        when (idx) {
            0 -> lfResHigh = !lfResHigh
            1 -> weightA = !weightA
            2 -> freeze = !freeze
            3 -> showMax = !showMax
            4 -> peakHold = !peakHold
            5 -> detectPeak = !detectPeak
            6 -> fastResponse = !fastResponse
            7 -> rmsMode = !rmsMode
            8 -> spectrogramMode = !spectrogramMode
        }
        invalidate()
    }

    fun update(m: MeterSnapshot, redraw: Boolean = true) {
        if (freeze) return
        snap = m
        val now = System.currentTimeMillis()
        val dtMs = if (lastSpecUpdateMs == 0L) 16f else (now - lastSpecUpdateMs).toFloat().coerceIn(8f, 80f)
        lastSpecUpdateMs = now
        val attackTau = when {
            rmsMode -> 150f
            fastResponse -> 24f
            else -> 52f
        }
        val decayTau = when {
            rmsMode -> 360f
            fastResponse -> 78f
            else -> 220f
        }
        val attackCoeff = (1f - kotlin.math.exp((-dtMs / attackTau).toDouble()).toFloat()).coerceIn(0.18f, 0.85f)
        val decayKeep = kotlin.math.exp((-dtMs / decayTau).toDouble()).toFloat().coerceIn(0.35f, 0.96f)
        val peakDrop = (if (fastResponse) 0.042f else 0.022f) * dtMs
        val phaseDrop = (if (fastResponse) 0.032f else 0.018f) * dtMs

        for (i in 0 until 64) {
            var v = m.spectrumAvg.getOrElse(i) { -90f }
            if (weightA) {
                val f = 16f * (2f * i / 63f + 0.01f)
                v += if (f < 2f) -6f else 0f
            }
            localAvg[i] = if (v > localAvg[i]) {
                localAvg[i] + (v - localAvg[i]) * attackCoeff
            } else {
                localAvg[i] * decayKeep + v * (1f - decayKeep)
            }
            // Maintain peak-hold memory locally from live spectrum so '清除' immediately clears the trace
            // instead of being overwritten by the PC's latched spectrumMax on the next frame.
            val pk = v
            if (peakHold) {
                if (pk > localPeak[i]) localPeak[i] = pk
            } else {
                localPeak[i] = max(pk, localPeak[i] - peakDrop)
            }
            val ph = m.phaseBins.getOrElse(i) { -90f }
            localPhaseAvg[i] = if (ph > localPhaseAvg[i]) {
                localPhaseAvg[i] + (ph - localPhaseAvg[i]) * attackCoeff
            } else {
                localPhaseAvg[i] * decayKeep + ph * (1f - decayKeep)
            }
            if (peakHold) {
                if (ph > localPhasePeak[i]) localPhasePeak[i] = ph
            } else {
                localPhasePeak[i] = max(ph, localPhasePeak[i] - phaseDrop)
            }
        }
        if (spectrogramMode && now - lastSpecHistMs >= 20L) {
            lastSpecHistMs = now
            val dst = specHist[specHistWrite]
            System.arraycopy(localAvg, 0, dst, 0, 64)
            specHistWrite = (specHistWrite + 1) % specHistCols
            if (specHistFilled < specHistCols) specHistFilled++

            // Push one smooth linearly-interpolated column directly into rolling Bitmap
            var bmp = specBitmap
            var px = specPixels
            if (bmp == null || px == null) {
                bmp = Bitmap.createBitmap(specHistCols, specBmpH, Bitmap.Config.ARGB_8888)
                px = IntArray(specHistCols * specBmpH)
                val bg = Color.parseColor("#131922")
                px.fill(bg)
                bmp.setPixels(px, 0, specHistCols, 0, 0, specHistCols, specBmpH)
                specBitmap = bmp
                specPixels = px
            }
            for (row in 0 until specBmpH) {
                val frac = (specBmpH - 1 - row).toFloat() / (specBmpH - 1).toFloat()
                val fIdx = frac * 63f
                val i1 = fIdx.toInt().coerceIn(0, 62)
                val i0 = (i1 - 1).coerceAtLeast(0)
                val i2 = (i1 + 1).coerceAtMost(63)
                val i3 = (i1 + 2).coerceAtMost(63)
                val t = fIdx - i1
                val t2 = t * t
                val t3 = t2 * t
                val p0 = localAvg[i0]
                val p1 = localAvg[i1]
                val p2 = localAvg[i2]
                val p3 = localAvg[i3]
                // Catmull-Rom cubic interpolation for crisp harmonic separation without banding
                val db = 0.5f * ((2f * p1) + (-p0 + p2) * t + (2f * p0 - 5f * p1 + 4f * p2 - p3) * t2 + (-p0 + 3f * p1 - 3f * p2 + p3) * t3)
                specColBuf[row] = if (db < -72f) Color.parseColor("#131922") else spectrogramColor(db)
            }
            // Shift bitmap pixels left by 1 column (fast arraycopy) and write newest column at right edge
            for (row in 0 until specBmpH) {
                val rowOff = row * specHistCols
                System.arraycopy(px, rowOff + 1, px, rowOff, specHistCols - 1)
                px[rowOff + specHistCols - 1] = specColBuf[row]
            }
            bmp.setPixels(px, 0, specHistCols, 0, 0, specHistCols, specBmpH)
        }
        if (now - lastCorrMs >= 16L) {
            lastCorrMs = now
            val cRaw = m.phaseCorr.coerceIn(-1f, 1f)
            dmgSmoothCorr += (cRaw - dmgSmoothCorr) * 0.28f
            dmgLastCorr = dmgSmoothCorr
            if (corrCount < corrCap) {
                corrHist[corrCount++] = dmgSmoothCorr
            } else {
                System.arraycopy(corrHist, 1, corrHist, 0, corrCap - 1)
                corrHist[corrCap - 1] = dmgSmoothCorr
            }
            if (m.phaseLrValid) {
                dmgLastValid = true
                val dst = dmgTrail[dmgTrailHead]
                for (i in 0 until 64) {
                    val target = m.phaseLrDb.getOrElse(i) { 0f }.coerceIn(-72f, 72f)
                    dmgSmoothBins[i] += (target - dmgSmoothBins[i]) * 0.32f
                    dst[i] = dmgSmoothBins[i]
                }
                dmgTrailHead = (dmgTrailHead + 1) % dmgTrailCap
                if (dmgTrailCount < dmgTrailCap) dmgTrailCount++
            }
        }
        if (redraw) invalidate()
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val now = System.currentTimeMillis()
                if (now - lastTapMs < 280L) {
                    zoomScale = 1f
                    inspectSpecFrac = -1f
                    invalidate()
                    return true
                }
                lastTapMs = now
                if (width > height) {
                    if (mainPanel != 0 && lastSpecRect.contains(event.x, event.y)) {
                        mainPanel = 0
                        inspectSpecFrac = -1f
                        invalidate()
                        return true
                    }
                    if (mainPanel != 1 && lastCorrRect.contains(event.x, event.y)) {
                        mainPanel = 1
                        inspectSpecFrac = -1f
                        invalidate()
                        return true
                    }
                    if (mainPanel != 2 && lastFanRect.contains(event.x, event.y)) {
                        mainPanel = 2
                        inspectSpecFrac = -1f
                        invalidate()
                        return true
                    }
                }
                if (innerRect.contains(event.x, event.y)) {
                    removeCallbacks(hideProbeRunnable)
                    inspectSpecFrac = ((event.x - innerRect.left) / max(1f, innerRect.width())).coerceIn(0f, 1f)
                    invalidate()
                    return true
                } else if (inspectSpecFrac >= 0f) {
                    inspectSpecFrac = -1f
                    invalidate()
                    return true
                }
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                if (event.pointerCount >= 2) {
                    val dx = event.getX(0) - event.getX(1)
                    val dy = event.getY(0) - event.getY(1)
                    prevPinchDist = kotlin.math.sqrt(dx * dx + dy * dy)
                }
            }
            MotionEvent.ACTION_MOVE -> {
                if (event.pointerCount >= 2 && prevPinchDist > 10f) {
                    val dx = event.getX(0) - event.getX(1)
                    val dy = event.getY(0) - event.getY(1)
                    val dist = kotlin.math.sqrt(dx * dx + dy * dy)
                    zoomScale = (zoomScale * (dist / prevPinchDist)).coerceIn(1f, 4f)
                    prevPinchDist = dist
                    invalidate()
                    return true
                } else if (event.pointerCount == 1 && inspectSpecFrac >= 0f && innerRect.width() > 1f) {
                    removeCallbacks(hideProbeRunnable)
                    inspectSpecFrac = ((event.x - innerRect.left) / max(1f, innerRect.width())).coerceIn(0f, 1f)
                    invalidate()
                    return true
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (inspectSpecFrac >= 0f) {
                    removeCallbacks(hideProbeRunnable)
                    postDelayed(hideProbeRunnable, 2000L)
                }
            }
        }
        return super.onTouchEvent(event)
    }

    override fun onDraw(canvas: Canvas) {
        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return
        drawAmbientBg(canvas, w, h, pal, bgPaint)

        val pad = 10f
        if (w > h) {
            // Modern Landscape: Spectrum (62%) | Correlation + Phase Fan (28%) | L/M/R (10%)
            val meterW = max(72f, min(110f, w * 0.095f))
            val midW = (w - meterW - pad * 4f) * 0.31f
            val specW = w - meterW - midW - pad * 4f

            val bigRect = RectF(pad, pad, pad + specW, h - pad)
            val midLeft = bigRect.right + pad
            val halfH = (h - pad * 3f) * 0.5f
            val topRightRect = RectF(midLeft, pad, midLeft + midW, pad + halfH)
            val botRightRect = RectF(midLeft, topRightRect.bottom + pad, midLeft + midW, h - pad)
            val meterRect = RectF(topRightRect.right + pad, pad, w - pad, h - pad)

            when (mainPanel) {
                1 -> {
                    lastCorrRect.set(bigRect)
                    lastSpecRect.set(topRightRect)
                    lastFanRect.set(botRightRect)
                }
                2 -> {
                    lastFanRect.set(bigRect)
                    lastSpecRect.set(topRightRect)
                    lastCorrRect.set(botRightRect)
                }
                else -> {
                    lastSpecRect.set(bigRect)
                    lastCorrRect.set(topRightRect)
                    lastFanRect.set(botRightRect)
                }
            }
            drawSpectrum(canvas, lastSpecRect)
            drawCorrelationTimeline(canvas, lastCorrRect)
            drawPhaseFan(canvas, lastFanRect)
            drawLevelMeters(canvas, meterRect)
        } else {
            // Portrait stack
            val specH = h * 0.48f
            val corrH = h * 0.17f
            val specRect = RectF(pad, pad, w - pad, specH)
            val corrRect = RectF(pad, specRect.bottom + pad, w - pad, specRect.bottom + pad + corrH)
            val fanRect = RectF(pad, corrRect.bottom + pad, w - pad - 88f, h - pad)
            val meterRect = RectF(fanRect.right + pad, corrRect.bottom + pad, w - pad, h - pad)
            drawSpectrum(canvas, specRect)
            drawCorrelationTimeline(canvas, corrRect)
            drawPhaseFan(canvas, fanRect)
            drawLevelMeters(canvas, meterRect)
        }
    }

    private fun spectrogramColor(db: Float): Int {
        // High-contrast thermal palette: deep black noise floor (-72 dB) -> emerald -> amber -> orange -> crimson -> magenta
        val lin = ((db + 72f) / 72f).coerceIn(0f, 1f)
        val t = lin * (1.28f - 0.28f * lin) // smooth zero-pow contrast lift for mid-level harmonics
        return when {
            t < 0.12f -> {
                val k = t / 0.12f
                Color.rgb((19 + k * 8).toInt(), (25 + k * 30).toInt(), (34 + k * 24).toInt())
            }
            t < 0.36f -> {
                val k = (t - 0.12f) / 0.24f
                Color.rgb((13 + k * 150).toInt(), (50 + k * 182).toInt(), (49 * (1f - k)).toInt())
            }
            t < 0.60f -> {
                val k = (t - 0.36f) / 0.24f
                Color.rgb((163 + k * 90).toInt(), (232 - k * 95).toInt(), (8 + k * 10).toInt())
            }
            t < 0.82f -> {
                val k = (t - 0.60f) / 0.22f
                Color.rgb(255, (137 - k * 105).toInt(), (18 + k * 72).toInt())
            }
            else -> {
                val k = (t - 0.82f) / 0.18f
                Color.rgb(255, (32 + k * 110).toInt(), (90 + k * 165).toInt())
            }
        }
    }

    private fun drawSpectrogramWaterfall(canvas: Canvas, rect: RectF) {
        val padL = 38f
        val padR = 14f
        val padT = 24f
        val padB = 22f
        val l = rect.left + padL
        val t = rect.top + padT
        val r = rect.right - padR
        val b = rect.bottom - padB
        innerRect.set(l, t, r, b)
        val iw = max(1f, r - l)
        val ih = max(1f, b - t)

        barPaint.color = Color.parseColor("#131922")
        canvas.drawRect(innerRect, barPaint)

        specBitmap?.let { bmp ->
            specSrcRect.set(0, 0, bmp.width, bmp.height)
            canvas.drawBitmap(bmp, specSrcRect, innerRect, specBmpPaint)
        }

        // Frequency axis labels on the left
        textPaint.textAlign = Paint.Align.RIGHT
        textPaint.textSize = 9.5f
        textPaint.color = pal.textMuted
        val labels = listOf(0.05f to "31", 0.25f to "125", 0.5f to "500", 0.68f to "1k", 0.85f to "4k", 0.96f to "16k")
        for ((frac, lbl) in labels) {
            val y = b - frac * ih
            canvas.drawText(lbl, l - 5f, y + 3f, textPaint)
        }
        textPaint.textAlign = Paint.Align.LEFT
        textPaint.textSize = 10.5f
        textPaint.color = pal.teal
        canvas.drawText("语谱图检测 (Waterfall) · ${if (rmsMode) "RMS" else "Peak"}", l, rect.top + 16f, textPaint)
        textPaint.textAlign = Paint.Align.RIGHT
        textPaint.textSize = 9.5f
        textPaint.color = pal.textMuted
        canvas.drawText("smooth scroll  |  320×256 log  |  -84..0 dB", r, rect.top + 16f, textPaint)
    }

    private fun drawSpectrum(canvas: Canvas, rect: RectF) {
        drawFrostedCard(canvas, rect, 16f, pal, panelBgPaint, panelBorderPaint)
        if (spectrogramMode) {
            drawSpectrogramWaterfall(canvas, rect)
            return
        }

        innerRect.set(rect.left + 44f, rect.top + 16f, rect.right - 38f, rect.bottom - 28f)
        if (innerRect.width() <= 10f || innerRect.height() <= 10f) return

        // dB grid lines + left/right ticks (0 .. -80)
        textPaint.textSize = 13f
        val fm = textPaint.fontMetrics
        val dbStep = 10f
        var db = 0f
        while (db >= -80f) {
            val y = innerRect.top + ((0f - db) / 80f) * innerRect.height()
            canvas.drawLine(innerRect.left, y, innerRect.right, y, gridPaint)
            val label = "${db.toInt()}"
            textPaint.color = Color.parseColor("#64748B")
            textPaint.textAlign = Paint.Align.RIGHT
            canvas.drawText(label, innerRect.left - 6f, y - (fm.ascent + fm.descent) * 0.5f, textPaint)
            textPaint.textAlign = Paint.Align.LEFT
            canvas.drawText(label, innerRect.right + 6f, y - (fm.ascent + fm.descent) * 0.5f, textPaint)
            db -= dbStep
        }

        // True log frequency axis: 16 Hz .. 20 kHz headroom, NO "20k" label!
        val minF = 16f
        val maxF = 20000f
        val logSpan = ln(maxF / minF)
        val freqTicks = arrayOf(
            16f to "16", 31.25f to "31", 62.5f to "62", 125f to "125",
            250f to "250", 500f to "500", 1000f to "1k", 2000f to "2k",
            4000f to "4k", 8000f to "8k", 16000f to "16k"
        )
        textPaint.textAlign = Paint.Align.CENTER
        textPaint.textSize = 13f
        for ((f, label) in freqTicks) {
            val frac = (ln(f / minF) / logSpan).coerceIn(0f, 1f)
            val x = innerRect.left + frac * innerRect.width()
            canvas.drawLine(x, innerRect.top, x, innerRect.bottom, gridPaint)
            canvas.drawText(label, x, innerRect.bottom + 18f, textPaint)
        }

        // Smooth cubic Bezier spectrum curves
        val visibleBands = max(16, (64f / zoomScale).toInt())
        for (i in 0 until visibleBands) {
            avgXs[i] = innerRect.left + (i.toFloat() / (visibleBands - 1)) * innerRect.width()
            avgYs[i] = innerRect.top + ((0f - localAvg[i].coerceIn(-80f, 0f)) / 80f) * innerRect.height()
            peakYs[i] = innerRect.top + ((0f - localPeak[i].coerceIn(-80f, 0f)) / 80f) * innerRect.height()
        }

        canvas.save()
        canvas.clipRect(innerRect)
        buildSmoothPath(avgXs, avgYs, visibleBands, avgPath, avgFillPath, innerRect.bottom)
        buildSmoothPath(avgXs, peakYs, visibleBands, maxPath)

        if (rainbowFillPaint.shader == null || lastRainbowL != innerRect.left || lastRainbowR != innerRect.right) {
            lastRainbowL = innerRect.left
            lastRainbowR = innerRect.right
            rainbowFillPaint.shader = LinearGradient(
                innerRect.left, 0f, innerRect.right, 0f,
                intArrayOf(
                    Color.parseColor("#A8A817B8"),
                    Color.parseColor("#A8C81E2E"),
                    Color.parseColor("#A8D86000"),
                    Color.parseColor("#A8B5A800"),
                    Color.parseColor("#A8009E1E"),
                    Color.parseColor("#A80098A8"),
                    Color.parseColor("#A81464D0"),
                    Color.parseColor("#A80D1C9E")
                ),
                floatArrayOf(0f, 0.17f, 0.30f, 0.43f, 0.56f, 0.72f, 0.87f, 1f),
                Shader.TileMode.CLAMP
            )
        }
        canvas.drawPath(avgFillPath, rainbowFillPaint)
        if (showMax) canvas.drawPath(maxPath, peakLinePaint)
        canvas.drawPath(avgPath, avgLinePaint)
        canvas.restore()

        // Minimal legend
        textPaint.textAlign = Paint.Align.LEFT
        textPaint.textSize = 13f
        textPaint.color = Color.parseColor("#FFEE44")
        canvas.drawText("• L+R", innerRect.left + 8f, innerRect.top + 16f, textPaint)
        if (showMax) {
            textPaint.color = Color.parseColor("#FF8822")
            canvas.drawText("• Max", innerRect.left + 64f, innerRect.top + 16f, textPaint)
        }
        // Touch crosshair inspector: exact Hz + Live dB + Max dB
        if (inspectSpecFrac >= 0f) {
            val ix = innerRect.left + inspectSpecFrac * innerRect.width()
            val freqHz = minF * kotlin.math.exp(inspectSpecFrac * logSpan)
            val bandIdx = ((inspectSpecFrac * (visibleBands - 1)).toInt()).coerceIn(0, visibleBands - 1)
            val liveDb = localAvg[bandIdx].coerceIn(-80f, 0f)
            val maxDb = localPeak[bandIdx].coerceIn(-80f, 0f)
            val iy = innerRect.top + ((0f - liveDb) / 80f) * innerRect.height()

            canvas.drawLine(ix, innerRect.top, ix, innerRect.bottom, zeroLineOrGrid(pal))
            canvas.drawLine(innerRect.left, iy, innerRect.right, iy, zeroLineOrGrid(pal))
            barPaint.color = Color.parseColor("#55FFEE44")
            canvas.drawCircle(ix, iy, 10f, barPaint)
            barPaint.color = if (pal.isDark) Color.parseColor("#FFEE44") else pal.teal
            canvas.drawCircle(ix, iy, 4.5f, barPaint)

            val fStr = if (freqHz >= 1000f) String.format(Locale.US, "%.2f kHz", freqHz / 1000f)
                       else String.format(Locale.US, "%.0f Hz", freqHz)
            val tip = String.format(Locale.US, "%s  |  %.1f dB  (Max %.1f)", fStr, liveDb, maxDb)
            textPaint.textSize = 12f
            val tw = textPaint.measureText(tip) + 20f
            val bx = (ix - tw * 0.5f).coerceIn(innerRect.left + 4f, innerRect.right - tw - 4f)
            val by = (iy - 36f).coerceIn(innerRect.top + 4f, innerRect.bottom - 30f)
            val tipRect = RectF(bx, by, bx + tw, by + 26f)
            drawFrostedCard(canvas, tipRect, 8f, pal, panelBgPaint, panelBorderPaint)
            textPaint.textAlign = Paint.Align.CENTER
            textPaint.color = pal.textPrimary
            canvas.drawText(tip, bx + tw * 0.5f, by + 17f, textPaint)
        }
    }

    private fun drawCorrelationTimeline(canvas: Canvas, rect: RectF) {
        // Unified card background matching PAZ fan, spectrum & loudness panels
        drawFrostedCard(canvas, rect, 16f, pal, panelBgPaint, panelBorderPaint)

        val l = rect.left + 38f
        val r = rect.right - 10f
        val t = rect.top + 20f
        val b = rect.bottom - 18f
        if (r <= l + 20f || b <= t + 20f) return
        val w = r - l
        val h = b - t
        val midY = t + h * 0.5f

        // Header: PHASE SPECTRUM (left), live r correlation chip (mid), LR (right)
        textPaint.textSize = 11f
        textPaint.textAlign = Paint.Align.LEFT
        textPaint.color = Color.parseColor("#94A3B8")
        canvas.drawText("PHASE SPECTRUM", rect.left + 10f, rect.top + 14f, textPaint)

        textPaint.textAlign = Paint.Align.RIGHT
        val corrColor = if (dmgLastCorr < 0f) "#F87171" else "#38BDF8"
        textPaint.color = Color.parseColor(corrColor)
        canvas.drawText("r=${String.format(Locale.US, "%+.2f", dmgLastCorr)}  LR", rect.right - 10f, rect.top + 14f, textPaint)

        // Vertical log-frequency grid (16 Hz .. 16k + headroom)
        val minLog = ln(16.0)
        val maxLog = ln(20000.0)
        val spanLog = maxLog - minLog
        val gridFreqs = floatArrayOf(20f, 40f, 100f, 200f, 400f, 1000f, 2000f, 4000f, 10000f, 16000f)
        val gridLabels = arrayOf("20", "40", "100", "200", "400", "1k", "2k", "4k", "10k", "16k")
        gridPaint.color = Color.parseColor("#1A2230")
        textPaint.textSize = 9.5f
        textPaint.textAlign = Paint.Align.CENTER
        textPaint.color = Color.parseColor("#64748B")
        for (i in gridFreqs.indices) {
            val u = ((ln(gridFreqs[i].toDouble()) - minLog) / spanLog).toFloat().coerceIn(0f, 1f)
            val gx = l + u * w
            canvas.drawLine(gx, t, gx, b, gridPaint)
            if (i % 2 == 1 || i == 0 || i == gridFreqs.lastIndex) {
                canvas.drawText(gridLabels[i], gx, b + 12f, textPaint)
            }
        }

        // Horizontal dB balance grid (LEFT +72..+24 / 0dB / -24..-72 RIGHT)
        val dbLevels = floatArrayOf(72f, 48f, 24f, 0f, -24f, -48f, -72f)
        val dbLabels = arrayOf("LEFT", "48", "24", "0dB", "24", "48", "RIGHT")
        textPaint.textSize = 9f
        textPaint.textAlign = Paint.Align.RIGHT
        for (i in dbLevels.indices) {
            val gy = midY - (dbLevels[i] / 72f) * (h * 0.46f)
            if (dbLevels[i] == 0f) {
                gridPaint.color = Color.parseColor("#334155")
                canvas.drawLine(l, gy, r, gy, gridPaint)
                textPaint.color = Color.parseColor("#38BDF8")
            } else {
                gridPaint.color = Color.parseColor("#141B26")
                canvas.drawLine(l, gy, r, gy, gridPaint)
                textPaint.color = Color.parseColor("#60A5FA")
            }
            if (i == 0 || i == 2 || i == 3 || i == 4 || i == 6) {
                canvas.drawText(dbLabels[i], l - 4f, gy + 3f, textPaint)
            }
        }

        // Layered fading rainbow persistence trails (oldest faint -> newest bright)
        canvas.save()
        canvas.clipRect(l, t, r, b)
        if (dmgLastValid && dmgTrailCount > 0) {
            val halfH = h * 0.46f
            for (age in 0 until dmgTrailCount) {
                val ringIdx = (dmgTrailHead - dmgTrailCount + age + dmgTrailCap) % dmgTrailCap
                val frame = dmgTrail[ringIdx]
                val normAge = (age + 1).toFloat() / dmgTrailCount.toFloat()
                val alpha = (24f + normAge * normAge * 231f).toInt().coerceIn(0, 255)
                corrLinePaint.strokeWidth = if (age == dmgTrailCount - 1) 2.2f else 1.25f
                for (i in 0 until 63) {
                    val x0 = l + (i / 63f) * w
                    val x1 = l + ((i + 1) / 63f) * w
                    val y0 = midY - (frame[i] / 72f) * halfH
                    val y1 = midY - (frame[i + 1] / 72f) * halfH
                    val c = dmgColors[i]
                    corrLinePaint.color = Color.argb(alpha, Color.red(c), Color.green(c), Color.blue(c))
                    canvas.drawLine(x0, y0, x1, y1, corrLinePaint)
                }
            }
        } else {
            // Flat calm 0dB rainbow center line while awaiting PC L/R phase frames
            corrLinePaint.strokeWidth = 1.6f
            for (i in 0 until 63) {
                val x0 = l + (i / 63f) * w
                val x1 = l + ((i + 1) / 63f) * w
                val c = dmgColors[i]
                corrLinePaint.color = Color.argb(120, Color.red(c), Color.green(c), Color.blue(c))
                canvas.drawLine(x0, midY, x1, midY, corrLinePaint)
            }
        }
        canvas.restore()
    }

    private fun drawPhaseFan(canvas: Canvas, rect: RectF) {
        drawFrostedCard(canvas, rect, 16f, pal, panelBgPaint, panelBorderPaint)

        val cx = rect.centerX()
        val baseY = rect.bottom - 24f
        val maxR = min(rect.width() * 0.44f, (rect.height() - 36f) * 0.92f)
        if (maxR <= 10f) return

        // Semicircle grid
        val arcRect = RectF()
        for (k in 1..4) {
            val r = maxR * (k / 4f)
            arcRect.set(cx - r, baseY - r, cx + r, baseY + r)
            fanArcPaint.color = Color.parseColor("#25344A")
            canvas.drawArc(arcRect, 180f, 180f, false, fanArcPaint)
        }
        // Baseline red Anti-Phase guide
        fanArcPaint.color = Color.parseColor("#99EF4444")
        canvas.drawLine(cx - maxR, baseY, cx + maxR, baseY, fanArcPaint)

        // Stereo angle guide lines
        fanArcPaint.color = Color.parseColor("#25344A")
        for (angDeg in intArrayOf(45, 90, 135)) {
            val rad = Math.toRadians(angDeg.toDouble())
            canvas.drawLine(cx, baseY, cx + (cos(rad) * maxR).toFloat(), baseY - (sin(rad) * maxR).toFloat(), fanArcPaint)
        }

        // Phase memory (peak hold) envelope + live dynamic phase trace in modern palette
        val n = localPhaseAvg.size
        if (n > 1) {
            val antiPhase = snap.phaseCorr < 0f
            // 1. Phase peak-hold memory fill & outline
            corrPosPath.reset()
            corrPosPath.moveTo(cx, baseY)
            for (i in 0 until n) {
                val frac = i.toFloat() / (n - 1)
                val ang = PI * (1.0 - frac)
                val db = localPhasePeak[i].coerceIn(-80f, 0f)
                val r = ((db + 80f) / 80f) * maxR
                corrPosPath.lineTo(cx + (cos(ang) * r).toFloat(), baseY - (sin(ang) * r).toFloat())
            }
            corrPosPath.lineTo(cx, baseY)
            corrPosPath.close()
            barPaint.color = if (antiPhase) Color.parseColor("#24F87171") else Color.parseColor("#2238BDF8")
            canvas.drawPath(corrPosPath, barPaint)
            fanTracePaint.strokeWidth = 1.4f
            fanTracePaint.color = if (antiPhase) Color.parseColor("#99F87171") else Color.parseColor("#8860A5FA")
            canvas.drawPath(corrPosPath, fanTracePaint)

            // 2. Live smooth dynamic phase trace + glow
            corrPosPath.reset()
            for (i in 0 until n) {
                val frac = i.toFloat() / (n - 1)
                val ang = PI * (1.0 - frac)
                val db = localPhaseAvg[i].coerceIn(-80f, 0f)
                val r = ((db + 80f) / 80f) * maxR
                val px = cx + (cos(ang) * r).toFloat()
                val py = baseY - (sin(ang) * r).toFloat()
                if (i == 0) corrPosPath.moveTo(px, py) else corrPosPath.lineTo(px, py)
            }
            fanTracePaint.strokeWidth = 5.0f
            fanTracePaint.color = if (antiPhase) Color.parseColor("#33F87171") else Color.parseColor("#3338BDF8")
            canvas.drawPath(corrPosPath, fanTracePaint)
            fanTracePaint.strokeWidth = 2.2f
            fanTracePaint.color = if (antiPhase) Color.parseColor("#F87171") else Color.parseColor("#38BDF8")
            canvas.drawPath(corrPosPath, fanTracePaint)
        }

        textPaint.textSize = 13f
        textPaint.color = Color.parseColor("#94A3B8")
        textPaint.textAlign = Paint.Align.LEFT
        canvas.drawText("Left", rect.left + 12f, rect.top + 20f, textPaint)
        textPaint.textAlign = Paint.Align.RIGHT
        canvas.drawText("Right", rect.right - 12f, rect.top + 20f, textPaint)
        textPaint.textAlign = Paint.Align.CENTER
        textPaint.color = Color.parseColor("#F87171")
        canvas.drawText("Anti Phase", cx, rect.bottom - 7f, textPaint)
    }

    private fun drawLevelMeters(canvas: Canvas, rect: RectF) {
        drawFrostedCard(canvas, rect, 16f, pal, panelBgPaint, panelBorderPaint)

        val l = rect.left + 10f
        val r = rect.right - 28f
        val t = rect.top + 24f
        val b = rect.bottom - 14f
        val barH = max(1f, b - t)
        val gap = 6f
        val barW = max(6f, (r - l - gap * 2f) / 3f)
        val labels = arrayOf("L", "M", "R")
        val vals = floatArrayOf(snap.rmsL, snap.rmsM, snap.rmsR)

        textPaint.textSize = 12f
        textPaint.textAlign = Paint.Align.CENTER
        for (i in 0 until 3) {
            val bx = l + i * (barW + gap)
            textPaint.color = Color.parseColor("#94A3B8")
            canvas.drawText(labels[i], bx + barW * 0.5f, rect.top + 16f, textPaint)

            // Segmented LED meter (0 .. -39 dB)
            val segs = 28
            val segGap = 2f
            val segH = (barH - segGap * (segs - 1)) / segs
            val norm = ((vals[i].coerceIn(-39f, 0f) + 39f) / 39f)
            val litCount = (norm * segs).toInt()
            for (s in 0 until segs) {
                val sy = b - (s + 1) * segH - s * segGap
                val lit = s < litCount
                val frac = s.toFloat() / segs
                barPaint.color = if (!lit) {
                    pal.meterOff
                } else when {
                    frac > 0.85f -> Color.parseColor("#EF4444")
                    frac > 0.68f -> Color.parseColor("#F59E0B")
                    else -> Color.parseColor("#34D399")
                }
                canvas.drawRoundRect(bx, sy, bx + barW, sy + segH, 2f, 2f, barPaint)
            }
        }

        // Right scale ticks
        textPaint.textAlign = Paint.Align.LEFT
        textPaint.textSize = 10f
        textPaint.color = Color.parseColor("#64748B")
        for (db in intArrayOf(0, -6, -12, -18, -24, -30, -39)) {
            val y = t + ((0f - db) / 39f) * barH + 3f
            canvas.drawText("$db", r + 4f, y, textPaint)
        }
    }
}
