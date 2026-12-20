package com.remotejsfx.dsp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.view.GestureDetector
import android.view.MotionEvent
import android.view.ScaleGestureDetector
import android.view.View
import java.util.Locale
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.ln
import kotlin.math.log10
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow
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
    val phaseBins: FloatArray = FloatArray(64) { -90f }
)

/**
 * View 1: TC Clarity M-style Loudness Radar (GPU hardware-accelerated Canvas).
 */
class LoudnessRadarView(context: Context) : View(context) {
    private val ringPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f
        color = Color.parseColor("#2A3240")
    }
    private val spokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.4f
        color = Color.parseColor("#1D2532")
    }
    private val needlePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeWidth = 4f
        color = Color.parseColor("#E6EDF3")
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#E6EDF3")
        typeface = Typeface.MONOSPACE
    }
    private val subPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#8B949E")
        typeface = Typeface.MONOSPACE
    }
    private val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#0D1117")
    }
    private val pillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#CC0D1117")
    }
    private val cardPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#161B22")
    }

    // Time-stamped history buffer: supports switching 30s / 1m / 3m / 4m / 6m / 10m without losing data.
    private val maxHistorySec = 600 // 10 min
    private val sampleHz = 5        // 5 samples/sec = 200ms resolution (3000 floats = 12 KB)
    private val maxSamples = maxHistorySec * sampleHz
    private val histLufs = FloatArray(maxSamples) { -70f }
    private val histTimeMs = LongArray(maxSamples) { 0L }
    private var histCount = 0
    private var histWriteIdx = 0
    private var lastSampleMs = 0L
    private var sessionStartMs = 0L

    private val windowPresetsSec = intArrayOf(30, 60, 180, 240, 360, 600)
    private val windowLabels = arrayOf("30s", "1m", "3m", "4m", "6m", "10m")
    private var windowIdx = 1 // Default: 1m (60s)
    private val windowBtnRects = Array(windowPresetsSec.size) { RectF() }

    private var snap = MeterSnapshot()
    private var targetLufs = -14f

    // Readable True Peak ballistic display: instant attack, 2s peak hold, 6 dB/s smooth fall
    private var tpDisplayL = -90f
    private var tpDisplayR = -90f
    private var tpHoldUntilMsL = 0L
    private var tpHoldUntilMsR = 0L
    private var tpLastUpdateMs = 0L
    private val tpHoldMs = 2000L
    private val tpFallDbPerSec = 6.0f

    init {
        setLayerType(LAYER_TYPE_HARDWARE, null)
    }

    fun setTargetLufs(target: Float) {
        targetLufs = target
        invalidate()
    }

    fun resetHistory() {
        histLufs.fill(-70f)
        histTimeMs.fill(0L)
        histCount = 0
        histWriteIdx = 0
        lastSampleMs = 0L
        sessionStartMs = 0L
        tpDisplayL = -90f
        tpDisplayR = -90f
        tpHoldUntilMsL = 0L
        tpHoldUntilMsR = 0L
        tpLastUpdateMs = 0L
        invalidate()
    }

    fun update(m: MeterSnapshot, redraw: Boolean = true) {
        snap = m
        val now = System.currentTimeMillis()
        val dtSec = if (tpLastUpdateMs > 0L) ((now - tpLastUpdateMs).coerceIn(0L, 500L) / 1000f) else 0f
        tpLastUpdateMs = now
        if (m.truePeakL >= tpDisplayL) {
            tpDisplayL = m.truePeakL
            tpHoldUntilMsL = now + tpHoldMs
        } else if (now >= tpHoldUntilMsL) {
            tpDisplayL = max(m.truePeakL, tpDisplayL - tpFallDbPerSec * dtSec)
        }
        if (m.truePeakR >= tpDisplayR) {
            tpDisplayR = m.truePeakR
            tpHoldUntilMsR = now + tpHoldMs
        } else if (now >= tpHoldUntilMsR) {
            tpDisplayR = max(m.truePeakR, tpDisplayR - tpFallDbPerSec * dtSec)
        }
        if (sessionStartMs == 0L && m.momentaryLufs > -69f) {
            sessionStartMs = now
        }
        val minIntervalMs = 1000L / sampleHz
        if (m.momentaryLufs > -69f && (lastSampleMs == 0L || now - lastSampleMs >= minIntervalMs)) {
            histLufs[histWriteIdx] = m.momentaryLufs
            histTimeMs[histWriteIdx] = now
            histWriteIdx = (histWriteIdx + 1) % maxSamples
            if (histCount < maxSamples) histCount++
            lastSampleMs = now
        }
        if (redraw) invalidate()
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (event.action == MotionEvent.ACTION_UP) {
            val x = event.x
            val y = event.y
            for (i in windowBtnRects.indices) {
                if (windowBtnRects[i].contains(x, y)) {
                    windowIdx = i
                    invalidate()
                    return true
                }
            }
        }
        return true
    }

    private fun lufsToRadius(lufs: Float, innerR: Float, outerR: Float): Float {
        val norm = ((lufs - (-42f)) / (0f - (-42f))).coerceIn(0f, 1f)
        return innerR + norm * (outerR - innerR)
    }

    private fun colorForLufs(lufs: Float): Int = when {
        lufs >= -3f -> Color.parseColor("#FF5252")
        lufs >= targetLufs + 2f -> Color.parseColor("#FFB300")
        lufs >= targetLufs - 8f -> Color.parseColor("#00E676")
        else -> Color.parseColor("#29B6F6")
    }

    private fun formatTime(sec: Int): String {
        val m = sec / 60
        val s = sec % 60
        return String.format(Locale.US, "%02d:%02d", m, s)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val w = width.toFloat()
        val h = height.toFloat()
        canvas.drawRect(0f, 0f, w, h, bgPaint)

        val isLandscape = w > h * 1.15f
        val windowSec = windowPresetsSec[windowIdx]
        val windowMs = windowSec * 1000L

        val curColor = colorForLufs(snap.momentaryLufs)
        val momStr = if (snap.momentaryLufs <= -69f) "--.-" else String.format(Locale.US, "%.1f", snap.momentaryLufs)
        var topCardBottom = 10f
        if (!isLandscape) {
            // Portrait: clean Momentary readout strip above radar
            val topBarH = min(86f, h * 0.105f)
            val topCard = RectF(w * 0.06f, 14f, w * 0.94f, topBarH + 6f)
            canvas.drawRoundRect(topCard, 14f, 14f, cardPaint)
            subPaint.textAlign = Paint.Align.LEFT
            subPaint.textSize = min(28f, topCard.height() * 0.34f)
            canvas.drawText("MOMENTARY", topCard.left + 20f, topCard.centerY() + subPaint.textSize * 0.34f, subPaint)
            textPaint.textAlign = Paint.Align.RIGHT
            textPaint.color = curColor
            textPaint.textSize = min(46f, topCard.height() * 0.58f)
            canvas.drawText("$momStr LUFS", topCard.right - 20f, topCard.centerY() + textPaint.textSize * 0.34f, textPaint)
            topCardBottom = topCard.bottom + 14f
        }

        // Radar geometry: in landscape, use FULL left-column height so the circle is large and labels never crowd
        val winBarH = if (isLandscape) 66f else 70f
        val radarR = if (isLandscape) {
            min((h - topCardBottom - winBarH - 12f) * 0.485f, w * 0.245f)
        } else {
            min(w * 0.41f, h * 0.275f)
        }
        val innerR = radarR * 0.18f
        val cx = if (isLandscape) w * 0.27f else w * 0.50f
        val cy = topCardBottom + radarR + (if (isLandscape) (h - topCardBottom - winBarH - 12f - radarR * 2f) * 0.5f else 10f)

        // Subtle radar disc backdrop
        val discBg = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#11161F")
        }
        canvas.drawCircle(cx, cy, radarR, discBg)

        // Crosshairs & 12-o'clock / 30-deg radial guidelines (UNDER sweep wedges)
        for (k in 0 until 12) {
            val ang = k * (PI / 6.0) - PI / 2.0
            val x1 = cx + cos(ang).toFloat() * innerR
            val y1 = cy + sin(ang).toFloat() * innerR
            val x2 = cx + cos(ang).toFloat() * radarR
            val y2 = cy + sin(ang).toFloat() * radarR
            spokePaint.color = if (k % 3 == 0) Color.parseColor("#2A3444") else Color.parseColor("#1B2230")
            canvas.drawLine(x1, y1, x2, y2, spokePaint)
        }

        // Concentric reference rings drawn UNDER the filled loudness sweep wedges
        val refs = floatArrayOf(-36f, -23f, -18f, -14f, -6f, 0f)
        for (db in refs) {
            val r = lufsToRadius(db, innerR, radarR)
            ringPaint.color = when (db) {
                targetLufs -> Color.parseColor("#00E676")
                -6f -> Color.parseColor("#88FFB300")
                0f -> Color.parseColor("#AAFF5252")
                else -> Color.parseColor("#44526A88")
            }
            ringPaint.strokeWidth = if (db == targetLufs) 2.6f else 1.5f
            canvas.drawCircle(cx, cy, r, ringPaint)
        }

        // Smooth continuous filled radar slices (TC Clarity M phosphor sweep style, NO spiky spoke gaps!)
        val bins = 180
        val binLufs = FloatArray(bins) { -70f }
        val binAge = FloatArray(bins) { 0f } // 0..1, newest = 1
        val nowMs = if (lastSampleMs > 0L) lastSampleMs else System.currentTimeMillis()
        val elapsedSec = if (sessionStartMs > 0L) ((nowMs - sessionStartMs) / 1000L).toInt().coerceAtLeast(0) else 0
        var latestBin = -1

        if (histCount > 0) {
            for (k in 0 until histCount) {
                val idx = (histWriteIdx - 1 - k + maxSamples) % maxSamples
                val t = histTimeMs[idx]
                val v = histLufs[idx]
                if (t == 0L || v <= -69f) continue
                val ageMs = nowMs - t
                if (ageMs < 0L || ageMs > windowMs) continue
                val frac = (((t - sessionStartMs).coerceAtLeast(0L) % windowMs).toFloat() / windowMs.toFloat())
                val b = (frac * bins).toInt().coerceIn(0, bins - 1)
                if (latestBin == -1) latestBin = b
                if (v > binLufs[b]) binLufs[b] = v
                val ageNorm = (1f - ageMs.toFloat() / windowMs.toFloat()).coerceIn(0.18f, 1f)
                if (ageNorm > binAge[b]) binAge[b] = ageNorm
            }
        }

        val wedgePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
        val sweepDeg = 360f / bins
        val padDeg = 0.25f // slight overlap so adjacent wedges fuse seamlessly with zero cracks
        for (b in 0 until bins) {
            val lufs = binLufs[b]
            if (lufs <= -69f) continue
            val rOut = lufsToRadius(lufs, innerR, radarR)
            val startDeg = -90f + b * sweepDeg - padDeg * 0.5f
            val baseColor = colorForLufs(lufs)
            val alpha = (binAge[b] * 215f).toInt().coerceIn(45, 225)
            wedgePaint.color = Color.argb(alpha, Color.red(baseColor), Color.green(baseColor), Color.blue(baseColor))
            val outerRect = RectF(cx - rOut, cy - rOut, cx + rOut, cy + rOut)
            canvas.drawArc(outerRect, startDeg, sweepDeg + padDeg, true, wedgePaint)
        }

        // Clean dark center hub (anchors the radar cleanly like Clarity M)
        val hubFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#0D1117") }
        canvas.drawCircle(cx, cy, innerR, hubFill)
        ringPaint.color = Color.parseColor("#2E3A4D")
        ringPaint.strokeWidth = 2f
        canvas.drawCircle(cx, cy, innerR, ringPaint)

        // Transparent scale labels aligned straight along 12-o'clock axis (NO black pill boxes, NO white needle)
        // Use a dedicated paint with shadow for clean contrast and identical right-aligned numeric column so 0 aligns with -6/-14/-18/-23/-36.
        val scaleLblPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textSize = (radarR * 0.072f).coerceIn(13f, 22f)
            typeface = Typeface.MONOSPACE
            textAlign = Paint.Align.CENTER
            setShadowLayer(4f, 0f, 1f, Color.BLACK)
        }
        val fm = scaleLblPaint.fontMetrics
        var lastLblY = Float.MAX_VALUE
        val minGap = scaleLblPaint.textSize * 1.05f
        for (db in refs) {
            val r = lufsToRadius(db, innerR, radarR)
            val ly = cy - r
            if (db != 0f && db != targetLufs && (lastLblY - ly) < minGap) continue
            lastLblY = ly
            scaleLblPaint.color = when (db) {
                targetLufs -> Color.parseColor("#00E676")
                -6f -> Color.parseColor("#FFB300")
                0f -> Color.parseColor("#FF5252")
                else -> Color.parseColor("#E6EDF3")
            }
            canvas.drawText("${db.toInt()}", cx, ly - (fm.ascent + fm.descent) * 0.5f, scaleLblPaint)
        }

        // Sweep window selector bar (30s / 1m / 3m / 4m / 6m / 10m) to fit full songs
        val winTop = cy + radarR + 14f
        val barLeft = if (isLandscape) w * 0.03f else w * 0.06f
        val barRight = if (isLandscape) w * 0.51f else w * 0.94f
        val gap = 6f
        val btnW = ((barRight - barLeft) - gap * (windowLabels.size - 1)) / windowLabels.size
        val btnH = if (isLandscape) 38f else 42f
        val btnPaint = Paint(Paint.ANTI_ALIAS_FLAG)
        val btnTxt = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textAlign = Paint.Align.CENTER
            textSize = 20f
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
        }
        for (i in windowLabels.indices) {
            val l = barLeft + i * (btnW + gap)
            val r = RectF(l, winTop, l + btnW, winTop + btnH)
            windowBtnRects[i].set(r)
            val active = (i == windowIdx)
            btnPaint.color = if (active) Color.parseColor("#1F6FEB") else Color.parseColor("#21262D")
            canvas.drawRoundRect(r, 10f, 10f, btnPaint)
            btnTxt.color = if (active) Color.WHITE else Color.parseColor("#9DA7B3")
            val bfm = btnTxt.fontMetrics
            canvas.drawText(windowLabels[i], r.centerX(), r.centerY() - (bfm.ascent + bfm.descent) * 0.5f, btnTxt)
        }

        // Elapsed / Cycle time caption
        subPaint.color = Color.parseColor("#8B949E")
        subPaint.textSize = 18f
        subPaint.textAlign = Paint.Align.CENTER
        val cycleElapsed = if (sessionStartMs > 0L) (elapsedSec % windowSec) else 0
        canvas.drawText(
            "扫描周期 ${formatTime(cycleElapsed)} / ${formatTime(windowSec)} (整圈)",
            (barLeft + barRight) * 0.5f,
            winTop + btnH + 22f,
            subPaint
        )

        // Numeric readout cards: 5 full-height cards in landscape (incl. MOMENTARY), 4 in portrait
        val tpMax = max(tpDisplayL, tpDisplayR)
        val tpColor = if (tpMax > -0.3f) Color.parseColor("#FF5252") else Color.parseColor("#E6EDF3")
        if (isLandscape) {
            val panelLeft = w * 0.54f
            val panelTop = 10f
            val panelW = w * 0.43f
            val panelAvailH = (h - panelTop - 10f).coerceAtLeast(180f)
            val rowH = panelAvailH / 5f
            drawMetricRow(canvas, panelLeft, panelTop, panelW, rowH, "MOMENTARY", momStr, "LUFS", curColor)
            drawMetricRow(canvas, panelLeft, panelTop + rowH, panelW, rowH, "SHORT-TERM", fmtLufs(snap.shortTermLufs), "LUFS", Color.parseColor("#4FC3F7"))
            drawMetricRow(canvas, panelLeft, panelTop + rowH * 2f, panelW, rowH, "INTEGRATED", fmtLufs(snap.integratedLufs), "LUFS", Color.parseColor("#00E676"))
            drawMetricRow(canvas, panelLeft, panelTop + rowH * 3f, panelW, rowH, "RANGE (LRA)", String.format(Locale.US, "%.1f", snap.lraLu), "LU", Color.parseColor("#FFB300"))
            drawMetricRow(canvas, panelLeft, panelTop + rowH * 4f, panelW, rowH, "TRUE PEAK L/R",
                "${fmtDb(tpDisplayL)} / ${fmtDb(tpDisplayR)}", "dBTP", tpColor)
        } else {
            val panelLeft = w * 0.06f
            val panelTop = winTop + btnH + 38f
            val panelW = w * 0.88f
            val panelAvailH = (h - panelTop - 16f).coerceAtLeast(160f)
            val rowH = panelAvailH / 4f
            drawMetricRow(canvas, panelLeft, panelTop, panelW, rowH, "SHORT-TERM", fmtLufs(snap.shortTermLufs), "LUFS", Color.parseColor("#4FC3F7"))
            drawMetricRow(canvas, panelLeft, panelTop + rowH, panelW, rowH, "INTEGRATED", fmtLufs(snap.integratedLufs), "LUFS", Color.parseColor("#00E676"))
            drawMetricRow(canvas, panelLeft, panelTop + rowH * 2f, panelW, rowH, "RANGE (LRA)", String.format(Locale.US, "%.1f", snap.lraLu), "LU", Color.parseColor("#FFB300"))
            drawMetricRow(canvas, panelLeft, panelTop + rowH * 3f, panelW, rowH, "TRUE PEAK L/R",
                "${fmtDb(tpDisplayL)} / ${fmtDb(tpDisplayR)}", "dBTP", tpColor)
        }
    }

    private fun drawMetricRow(canvas: Canvas, x: Float, y: Float, w: Float, h: Float, label: String, value: String, unit: String, valColor: Int) {
        val card = RectF(x, y + 5f, x + w, y + h - 5f)
        canvas.drawRoundRect(card, 14f, 14f, cardPaint)

        subPaint.color = Color.parseColor("#8B949E")
        subPaint.textAlign = Paint.Align.LEFT
        subPaint.textSize = min(30f, h * 0.27f)
        val sfm = subPaint.fontMetrics
        canvas.drawText(label, card.left + 20f, card.centerY() - (sfm.ascent + sfm.descent) * 0.5f, subPaint)

        textPaint.textAlign = Paint.Align.RIGHT
        textPaint.color = valColor
        textPaint.textSize = min(42f, h * 0.40f)
        val tfm = textPaint.fontMetrics
        canvas.drawText("$value $unit", card.right - 20f, card.centerY() - (tfm.ascent + tfm.descent) * 0.5f, textPaint)
    }

    private fun fmtLufs(v: Float): String = if (v <= -69f) "--.-" else String.format(Locale.US, "%.1f", v)
    private fun fmtDb(v: Float): String = if (v <= -89f) "-∞" else String.format(Locale.US, "%.1f", v)
}

/**
 * View 2: Faithful Waves PAZ Analyzer-style view (dark blue-black graticule, GPU Canvas).
 * - Full-width top Frequency display (8..16k Hz, 0..-80 dB, yellow L+R + orange Max L+R).
 * - Bottom-left PAZ Position 180-deg semicircle (blue in-phase / red Anti-Phase arcs,
 *   ±45° diagonals, bottom 0..-80..0 axis, silver-grey spiky live polygon + orange Max contour).
 * - Bottom-right 3 vertical meters (L yellow-orange, L+R blue-violet, R yellow-orange)
 *   with 0..-39 dB ticks on both sides and per-bar numeric readout boxes.
 */
class PazAnalyzerView(context: Context) : View(context) {
    private val bgPaint = Paint().apply { color = Color.parseColor("#0D1117") }
    private val framePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f
        color = Color.parseColor("#3B4758")
    }
    private val pazGradPaint = Paint().apply { style = Paint.Style.FILL }
    private val gridBluePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#2A418C")
        strokeWidth = 1.4f
    }
    private val gridDashBluePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        color = Color.parseColor("#3654B8")
        strokeWidth = 1.4f
        pathEffect = DashPathEffect(floatArrayOf(5f, 5f), 0f)
    }
    private val gridRedArcPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        color = Color.parseColor("#B52424")
        strokeWidth = 1.6f
    }
    private val gridBlueArcPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        color = Color.parseColor("#2D5BFF")
        strokeWidth = 1.5f
    }
    private val peakLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.6f
        color = Color.parseColor("#FF8811")
    }
    private val avgLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.6f
        color = Color.parseColor("#FFEE33")
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#C9D1D9")
        typeface = Typeface.MONOSPACE
    }

    private var snap = MeterSnapshot()
    private val localAvg = FloatArray(64) { -85f }
    private val localPeak = FloatArray(64) { -85f }
    private val phaseBinsCount = 64
    private val phaseBins = FloatArray(phaseBinsCount) { 0f }
    private val phaseMaxBins = FloatArray(phaseBinsCount) { 0f }
    private val clipLatched = BooleanArray(3) { false }
    private val meterPeakHold = floatArrayOf(-90f, -90f, -90f)
    private val meterClipRects = Array(3) { RectF() }
    private val meterReadoutRects = Array(3) { RectF() }
    private val meterAreaRect = RectF()
    private val rainbowFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }

    // 2x4 control states (Waves PAZ layout)
    var lfResOn = false
    var weightA = false
    var frozen = false
    var showMax = true
    var peakHold = true
    var detectPeak = true
    var fastResponse = false

    private val btnLabels = arrayOf("LF res", "Weight", "Freeze", "Show Max", "Peak Hold", "Clear", "Detect", "Response")
    private val btnRects = Array(8) { RectF() }

    // Pinch-to-zoom state
    private var zoomScale = 1f
    private val scaleDetector = ScaleGestureDetector(context, object : ScaleGestureDetector.SimpleOnScaleGestureListener() {
        override fun onScale(detector: ScaleGestureDetector): Boolean {
            zoomScale = (zoomScale * detector.scaleFactor).coerceIn(1f, 3.5f)
            invalidate()
            return true
        }
    })
    private val tapDetector = GestureDetector(context, object : GestureDetector.SimpleOnGestureListener() {
        override fun onDoubleTap(e: MotionEvent): Boolean {
            zoomScale = 1f
            invalidate()
            return true
        }
    })

    init {
        setLayerType(LAYER_TYPE_HARDWARE, null)
    }

    fun update(m: MeterSnapshot, redraw: Boolean = true) {
        if (frozen) return
        snap = m
        val sumPeakMinus6 = sumDbMinus6(m.truePeakL, m.truePeakR)
        if (m.truePeakL >= -0.05f) clipLatched[0] = true
        if (sumPeakMinus6 >= -0.05f) clipLatched[1] = true
        if (m.truePeakR >= -0.05f) clipLatched[2] = true
        val liveMeters = if (detectPeak) floatArrayOf(m.truePeakL, sumPeakMinus6, m.truePeakR)
                         else floatArrayOf(m.rmsL, m.rmsM, m.rmsR)
        for (i in 0 until 3) {
            meterPeakHold[i] = max(meterPeakHold[i], liveMeters[i])
        }
        val alpha = if (fastResponse) 0.65f else 0.28f
        for (i in 0 until 64) {
            val wOffset = if (weightA) aWeightOffset(i) else 0f
            val vAvg = (m.spectrumAvg[i] + wOffset).coerceIn(-85f, 6f)
            localAvg[i] = localAvg[i] * (1f - alpha) + vAvg * alpha
            // Track localPeak from live vAvg so tapping Clear immediately clears Max L+R
            // without snapping back to PC's un-reset peakHold_.
            if (peakHold) {
                localPeak[i] = max(localPeak[i], vAvg)
            } else {
                localPeak[i] = max(vAvg, localPeak[i] - 0.55f)
            }
        }

        // Render REAL 64-bin sample-level polar histogram sent from PC MasterMeter.h (-90..+90 deg)
        val phaseAlpha = if (fastResponse) 0.75f else 0.42f
        for (b in 0 until phaseBinsCount) {
            val target = ((m.phaseBins[b] + 80f) / 80f).coerceIn(0f, 1f)
            phaseBins[b] = if (target > phaseBins[b]) target else (phaseBins[b] * (1f - phaseAlpha) + target * phaseAlpha)
            if (peakHold) {
                phaseMaxBins[b] = max(phaseMaxBins[b], phaseBins[b])
            } else {
                phaseMaxBins[b] = max(phaseBins[b], phaseMaxBins[b] - 0.01f)
            }
        }
        if (redraw) invalidate()
    }

    private fun sumDbMinus6(dbL: Float, dbR: Float): Float {
        if (dbL <= -89f && dbR <= -89f) return -90f
        val linL = if (dbL <= -89f) 0.0 else 10.0.pow(dbL / 20.0)
        val linR = if (dbR <= -89f) 0.0 else 10.0.pow(dbR / 20.0)
        val sum = (linL + linR) * 0.5 // (L + R) - 6 dB
        return if (sum <= 1e-5) -90f else (20.0 * log10(sum)).toFloat()
    }

    private fun aWeightOffset(band: Int): Float {
        return if (band < 12) -18f * (1f - band / 12f) else if (band > 54) -6f * ((band - 54f) / 10f) else 0f
    }

    private fun isButtonActive(idx: Int): Boolean = when (idx) {
        0 -> lfResOn
        1 -> weightA
        2 -> frozen
        3 -> showMax
        4 -> peakHold
        6 -> detectPeak
        7 -> fastResponse
        else -> false
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        scaleDetector.onTouchEvent(event)
        tapDetector.onTouchEvent(event)
        if (event.action == MotionEvent.ACTION_UP) {
            val x = event.x
            val y = event.y
            for (i in 0 until 3) {
                if (meterClipRects[i].contains(x, y)) {
                    clipLatched[i] = false
                    invalidate()
                    return true
                }
                if (meterReadoutRects[i].contains(x, y)) {
                    meterPeakHold[i] = -90f
                    invalidate()
                    return true
                }
            }
            if (meterAreaRect.contains(x, y)) {
                clipLatched.fill(false)
                invalidate()
                return true
            }
            for (i in 0 until 8) {
                if (btnRects[i].contains(x, y)) {
                    when (i) {
                        0 -> lfResOn = !lfResOn
                        1 -> weightA = !weightA
                        2 -> frozen = !frozen
                        3 -> showMax = !showMax
                        4 -> peakHold = !peakHold
                        5 -> { localPeak.fill(-85f); phaseMaxBins.fill(0f); clipLatched.fill(false); meterPeakHold.fill(-90f) }
                        6 -> detectPeak = !detectPeak
                        7 -> fastResponse = !fastResponse
                    }
                    invalidate()
                    return true
                }
            }
        }
        return true
    }

    private fun drawPazBackdrop(canvas: Canvas, rect: RectF) {
        pazGradPaint.shader = LinearGradient(
            0f, rect.top, 0f, rect.bottom,
            intArrayOf(Color.parseColor("#000E4A"), Color.parseColor("#000626"), Color.parseColor("#000010")),
            floatArrayOf(0f, 0.55f, 1f),
            Shader.TileMode.CLAMP
        )
        canvas.drawRect(rect, pazGradPaint)
        canvas.drawRect(rect, framePaint)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val w = width.toFloat()
        val h = height.toFloat()
        canvas.drawRect(0f, 0f, w, h, bgPaint)

        val isLandscape = w > h * 1.15f
        val pad = if (isLandscape) 8f else 12f
        val mBg = Paint().apply { color = Color.parseColor("#181C22") }

        val gridCols: Int
        val gridRows: Int
        val gridRect: RectF

        if (isLandscape) {
            // Classic Waves PAZ pro landscape layout:
            // - Right full-height column: tall slim 3 vertical meters
            // - Left top: rainbow frequency spectrum
            // - Left bottom: large SPD semicircle + roomy 2x4 (4 rows x 2 cols) control buttons
            val meterW = (w * 0.165f).coerceIn(180f, 300f)
            val leftW = w - meterW - pad * 3

            val meterRect = RectF(w - pad - meterW, pad, w - pad, h - pad)
            meterAreaRect.set(meterRect)
            canvas.drawRect(meterRect, mBg)
            canvas.drawRect(meterRect, framePaint)
            drawThreeMeters(canvas, meterRect)

            val specH = (h - pad * 3) * 0.54f
            val specRect = RectF(pad, pad, pad + leftW, pad + specH)
            drawPazBackdrop(canvas, specRect)
            drawSpectrum(canvas, specRect)

            val bottomTop = specRect.bottom + pad
            val bottomBottom = h - pad
            val fanW = (leftW - pad) * 0.62f
            val fanRect = RectF(pad, bottomTop, pad + fanW, bottomBottom)
            drawPazBackdrop(canvas, fanRect)
            drawPhaseFan(canvas, fanRect)

            gridRect = RectF(fanRect.right + pad, bottomTop, pad + leftW, bottomBottom)
            gridCols = 2
            gridRows = 4
        } else {
            val ctrlH = min(116f, h * 0.145f)
            val bodyH = h - ctrlH - pad * 3

            val specH = bodyH * 0.60f
            val specRect = RectF(pad, pad, w - pad, pad + specH)
            drawPazBackdrop(canvas, specRect)
            drawSpectrum(canvas, specRect)

            val bottomTop = specRect.bottom + pad
            val bottomBottom = pad + bodyH
            val fanW = (w - pad * 3) * 0.71f
            val fanRect = RectF(pad, bottomTop, pad + fanW, bottomBottom)
            drawPazBackdrop(canvas, fanRect)
            drawPhaseFan(canvas, fanRect)

            val meterRect = RectF(fanRect.right + pad, bottomTop, w - pad, bottomBottom)
            meterAreaRect.set(meterRect)
            canvas.drawRect(meterRect, mBg)
            canvas.drawRect(meterRect, framePaint)
            drawThreeMeters(canvas, meterRect)

            gridRect = RectF(pad, pad * 2 + bodyH, w - pad, h - pad)
            gridCols = 4
            gridRows = 2
        }

        // Control button grid (4x2 portrait, 2x4 landscape)
        val btnGap = 6f
        val bw = (gridRect.width() - btnGap * (gridCols - 1)) / gridCols
        val bh = (gridRect.height() - btnGap * (gridRows - 1)) / gridRows
        val btnTextPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textAlign = Paint.Align.CENTER
            textSize = (bh * 0.42f).coerceIn(14f, 26f)
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
        }
        val bfm = btnTextPaint.fontMetrics
        for (i in 0 until 8) {
            val row = i / gridCols
            val col = i % gridCols
            val l = gridRect.left + col * (bw + btnGap)
            val t = gridRect.top + row * (bh + btnGap)
            val r = RectF(l, t, l + bw, t + bh)
            btnRects[i].set(r)
            val active = isButtonActive(i)
            val bp = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = if (active) Color.parseColor("#0E4A66") else Color.parseColor("#21262D")
            }
            canvas.drawRoundRect(r, 8f, 8f, bp)
            val border = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                style = Paint.Style.STROKE
                strokeWidth = 1.6f
                color = if (active) Color.parseColor("#38BDF8") else Color.parseColor("#3B4758")
            }
            canvas.drawRoundRect(r, 8f, 8f, border)
            btnTextPaint.color = if (active) Color.parseColor("#E0F7FA") else Color.parseColor("#C9D1D9")
            canvas.drawText(btnLabels[i], r.centerX(), r.centerY() - (bfm.ascent + bfm.descent) * 0.5f, btnTextPaint)
        }
    }

    private fun drawSpectrum(canvas: Canvas, rect: RectF) {
        val inner = RectF(rect.left + 40f, rect.top + 14f, rect.right - 14f, rect.bottom - 28f)
        textPaint.color = Color.parseColor("#B8C4D8")
        textPaint.textSize = 18f
        textPaint.textAlign = Paint.Align.RIGHT
        val fm = textPaint.fontMetrics
        val dbLevels = floatArrayOf(0f, -20f, -40f, -60f, -80f)
        for (db in dbLevels) {
            val y = inner.top + ((0f - db) / 80f) * inner.height()
            canvas.drawLine(inner.left, y, inner.right, y, gridBluePaint)
            canvas.drawText("${db.toInt()}", inner.left - 6f, y - (fm.ascent + fm.descent) * 0.5f, textPaint)
        }

        // True log frequency axis aligned with MasterMeter.h (16 Hz .. 20 kHz)
        // Leaves real 16k-20k headroom to the right of the 16k grid line and keeps labels aligned with FFT bands.
        val minF = 16f
        val maxF = 20000f
        val logSpan = ln(maxF / minF)
        val freqTicks = arrayOf(
            16f to "16", 31.25f to "31", 62.5f to "62", 125f to "125",
            250f to "250", 500f to "500", 1000f to "1k", 2000f to "2k",
            4000f to "4k", 8000f to "8k", 16000f to "16k", 20000f to "20k"
        )
        textPaint.textAlign = Paint.Align.CENTER
        textPaint.textSize = 16f
        for ((f, label) in freqTicks) {
            val frac = (ln(f / minF) / logSpan).coerceIn(0f, 1f)
            val x = inner.left + frac * inner.width()
            canvas.drawLine(x, inner.top, x, inner.bottom, gridBluePaint)
            // Shift 20k slightly right/smaller or skip label overlap if 16k and 20k are close
            if (f == 20000f) {
                textPaint.textAlign = Paint.Align.RIGHT
                textPaint.textSize = 13f
                canvas.drawText(label, inner.right + 10f, inner.bottom + 20f, textPaint)
                textPaint.textAlign = Paint.Align.CENTER
                textPaint.textSize = 16f
            } else {
                canvas.drawText(label, x, inner.bottom + 20f, textPaint)
            }
        }

        // Legend (upper-left, matching PAZ)
        val legPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textSize = 18f
            textAlign = Paint.Align.LEFT
            typeface = Typeface.MONOSPACE
        }
        legPaint.color = Color.parseColor("#FFEE33")
        canvas.drawText("• L+R", inner.left + 12f, inner.top + 18f, legPaint)
        if (showMax) {
            legPaint.color = Color.parseColor("#FF8811")
            canvas.drawText("• Max L+R", inner.left + 88f, inner.top + 18f, legPaint)
        }

        canvas.save()
        canvas.clipRect(inner)
        val visibleBands = max(16, (64f / zoomScale).toInt())
        val avgPath = Path()
        val avgFillPath = Path()
        val maxPath = Path()
        var lastX = inner.left
        for (i in 0 until visibleBands) {
            val x = inner.left + (i.toFloat() / (visibleBands - 1)) * inner.width()
            val yAvg = inner.top + ((0f - localAvg[i].coerceIn(-80f, 0f)) / 80f) * inner.height()
            val yMax = inner.top + ((0f - localPeak[i].coerceIn(-80f, 0f)) / 80f) * inner.height()
            if (i == 0) {
                avgPath.moveTo(x, yAvg)
                avgFillPath.moveTo(x, inner.bottom)
                avgFillPath.lineTo(x, yAvg)
                maxPath.moveTo(x, yMax)
            } else {
                avgPath.lineTo(x, yAvg)
                avgFillPath.lineTo(x, yAvg)
                maxPath.lineTo(x, yMax)
            }
            lastX = x
        }
        avgFillPath.lineTo(lastX, inner.bottom)
        avgFillPath.close()

        // Horizontal frequency-band rainbow gradient fill (Sub/Magenta -> Red -> Orange -> Yellow -> Green -> Cyan -> Blue)
        rainbowFillPaint.shader = LinearGradient(
            inner.left, 0f, inner.right, 0f,
            intArrayOf(
                Color.parseColor("#B5A817B8"),
                Color.parseColor("#B5C81E2E"),
                Color.parseColor("#B5D86000"),
                Color.parseColor("#B5B5A800"),
                Color.parseColor("#B5009E1E"),
                Color.parseColor("#B50098A8"),
                Color.parseColor("#B51464D0"),
                Color.parseColor("#B50D1C9E")
            ),
            floatArrayOf(0f, 0.17f, 0.30f, 0.43f, 0.56f, 0.72f, 0.87f, 1f),
            Shader.TileMode.CLAMP
        )
        canvas.drawPath(avgFillPath, rainbowFillPaint)
        if (showMax) canvas.drawPath(maxPath, peakLinePaint)
        canvas.drawPath(avgPath, avgLinePaint)
        canvas.restore()

        if (zoomScale > 1.05f) {
            textPaint.textAlign = Paint.Align.RIGHT
            textPaint.color = Color.parseColor("#FFEE33")
            canvas.drawText(String.format(Locale.US, "ZOOM %.1fx (双击重置)", zoomScale), inner.right - 8f, inner.top + 22f, textPaint)
        }
    }

    private fun drawPhaseFan(canvas: Canvas, rect: RectF) {
        val cx = rect.centerX()
        val baseY = rect.bottom - 30f
        val availH = (baseY - (rect.top + 22f)).coerceAtLeast(40f)
        val availW = (rect.width() * 0.46f).coerceAtLeast(40f)
        val fanR = min(availW, availH)

        // Concentric semicircles: blue inside -60..+60 deg, red only beyond ±60 deg (Waves PAZ Manual p.6)
        val ringFracs = floatArrayOf(0.25f, 0.50f, 0.75f, 1.0f)
        for (i in ringFracs.indices) {
            val r = fanR * ringFracs[i]
            val rr = RectF(cx - r, baseY - r, cx + r, baseY + r)
            // Left Anti-Phase danger zone (>60°: 180..210)
            canvas.drawArc(rr, 180f, 30f, false, gridRedArcPaint)
            // Main zone (-60..+60: 210..330)
            canvas.drawArc(rr, 210f, 120f, false, gridBlueArcPaint)
            // Right Anti-Phase danger zone (>60°: 330..360)
            canvas.drawArc(rr, 330f, 30f, false, gridRedArcPaint)
        }
        // Bottom baseline
        canvas.drawLine(cx - fanR, baseY, cx + fanR, baseY, gridBluePaint)

        // Radial guide lines: ±45° dashed blue (Left/Right boundary) + 0° center dashed blue
        for (deg in floatArrayOf(-45f, 0f, 45f)) {
            val rad = (270f + deg) * (PI / 180.0)
            canvas.drawLine(cx, baseY, cx + cos(rad).toFloat() * fanR, baseY + sin(rad).toFloat() * fanR, gridDashBluePaint)
        }

        // Real-time PAZ Position spiky silver-grey translucent polygon
        val livePath = Path()
        livePath.moveTo(cx, baseY)
        for (b in 0 until phaseBinsCount) {
            val t = b.toFloat() / (phaseBinsCount - 1)
            val deg = -90f + t * 180f
            val rad = (270f + deg) * (PI / 180.0)
            val r = phaseBins[b].coerceIn(0f, 1f) * fanR
            livePath.lineTo(cx + cos(rad).toFloat() * r, baseY + sin(rad).toFloat() * r)
        }
        livePath.lineTo(cx, baseY)
        livePath.close()

        val liveFill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = Color.parseColor("#8C6F7A94")
        }
        canvas.drawPath(livePath, liveFill)

        // Bright orange Max memory contour outline (matching Waves PAZ Position)
        if (showMax) {
            val maxPath = Path()
            var started = false
            for (b in 0 until phaseBinsCount) {
                val t = b.toFloat() / (phaseBinsCount - 1)
                val deg = -90f + t * 180f
                val rad = (270f + deg) * (PI / 180.0)
                val r = phaseMaxBins[b].coerceIn(0f, 1f) * fanR
                val px = cx + cos(rad).toFloat() * r
                val py = baseY + sin(rad).toFloat() * r
                if (!started) {
                    maxPath.moveTo(px, py)
                    started = true
                } else {
                    maxPath.lineTo(px, py)
                }
            }
            val maxStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                style = Paint.Style.STROKE
                strokeWidth = 2.6f
                strokeJoin = Paint.Join.ROUND
                color = Color.parseColor("#FF8811")
            }
            canvas.drawPath(maxPath, maxStroke)
        }

        // Corner labels: Left / Right / Anti Phase (red)
        val lblPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#B8C4D8")
            textSize = 18f
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
        }
        lblPaint.textAlign = Paint.Align.LEFT
        canvas.drawText("Left", rect.left + 10f, rect.top + 24f, lblPaint)
        lblPaint.textAlign = Paint.Align.RIGHT
        canvas.drawText("Right", rect.right - 10f, rect.top + 24f, lblPaint)

        val antiPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#E53935")
            textSize = 15f
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
        }
        antiPaint.textAlign = Paint.Align.LEFT
        canvas.drawText("Anti Phase", rect.left + 10f, baseY - 8f, antiPaint)
        antiPaint.textAlign = Paint.Align.RIGHT
        canvas.drawText("Anti Phase", rect.right - 10f, baseY - 8f, antiPaint)

        // Bottom horizontal axis dB labels: 0 -20 -40 -60 -80 -60 -40 -20 0
        val axisLbl = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#C9D1D9")
            textAlign = Paint.Align.CENTER
            textSize = 14f
            typeface = Typeface.MONOSPACE
        }
        val axisMarks = arrayOf(
            -1.0f to "0", -0.75f to "-20", -0.50f to "-40", -0.25f to "-60",
            0.0f to "-80",
            0.25f to "-60", 0.50f to "-40", 0.75f to "-20", 1.0f to "0"
        )
        for ((frac, txt) in axisMarks) {
            canvas.drawText(txt, cx + frac * fanR, rect.bottom - 8f, axisLbl)
        }
    }

    private fun drawThreeMeters(canvas: Canvas, rect: RectF) {
        val peaks = floatArrayOf(snap.truePeakL, sumDbMinus6(snap.truePeakL, snap.truePeakR), snap.truePeakR)
        val vals = if (detectPeak) peaks else floatArrayOf(snap.rmsL, snap.rmsM, snap.rmsR)
        val sidePad = 30f
        val innerLeft = rect.left + sidePad
        val innerRight = rect.right - sidePad
        val innerW = (innerRight - innerLeft).coerceAtLeast(36f)
        val colW = innerW / 3f
        val clipH = 8f
        val barTop = rect.top + 18f
        val readoutH = 26f
        val barBottom = rect.bottom - readoutH - 12f
        val barH = (barBottom - barTop).coerceAtLeast(24f)

        // Dual-side 0..-39 dB ticks (matching Waves PAZ Analyzer meters)
        val tickPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#D8DEE9")
            textSize = 12f
            typeface = Typeface.MONOSPACE
        }
        val tfm = tickPaint.fontMetrics
        val stepDbs = intArrayOf(0, -6, -12, -18, -24, -30, -36, -39)
        for (db in stepDbs) {
            val y = barTop + ((0f - db) / 39f) * barH
            val ty = y - (tfm.ascent + tfm.descent) * 0.5f
            tickPaint.textAlign = Paint.Align.RIGHT
            canvas.drawText("$db", innerLeft - 4f, ty, tickPaint)
            tickPaint.textAlign = Paint.Align.LEFT
            canvas.drawText("$db", innerRight + 4f, ty, tickPaint)
        }

        val trackP = Paint().apply { color = Color.parseColor("#4B515C") }
        val borderP = Paint().apply {
            style = Paint.Style.STROKE
            strokeWidth = 1.4f
            color = Color.parseColor("#111318")
        }
        val numBg = Paint().apply { color = Color.parseColor("#0A0C10") }
        val numTxt = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textAlign = Paint.Align.CENTER
            textSize = 14f
            typeface = Typeface.MONOSPACE
        }
        val nfm = numTxt.fontMetrics

        for (i in 0 until 3) {
            val cx = innerLeft + colW * (i + 0.5f)
            val bw = colW * 0.66f
            val barLeft = cx - bw * 0.5f
            val barRight = cx + bw * 0.5f

            // Clip indicator cap above meter
            val clipRect = RectF(barLeft, barTop - clipH - 3f, barRight, barTop - 3f)
            meterClipRects[i].set(clipRect.left - 4f, clipRect.top - 4f, clipRect.right + 4f, clipRect.bottom + 4f)
            val clipP = Paint().apply {
                color = if (clipLatched[i]) Color.parseColor("#FF1F1F") else Color.parseColor("#2A0A0A")
            }
            canvas.drawRect(clipRect, clipP)
            canvas.drawRect(clipRect, borderP)

            // Meter background
            val bg = RectF(barLeft, barTop, barRight, barBottom)
            canvas.drawRect(bg, trackP)
            canvas.drawRect(bg, borderP)

            // Filled level bar: L/R yellow->orange, L+R blue->violet
            val norm = ((vals[i] - (-39f)) / 39f).coerceIn(0f, 1f)
            val fillTop = barBottom - norm * barH
            val fg = Paint().apply {
                shader = if (i == 1) {
                    LinearGradient(
                        0f, barTop, 0f, barBottom,
                        Color.parseColor("#4C5CFF"), Color.parseColor("#9AAEFF"),
                        Shader.TileMode.CLAMP
                    )
                } else {
                    LinearGradient(
                        0f, barTop, 0f, barBottom,
                        Color.parseColor("#FF6F00"), Color.parseColor("#FFD600"),
                        Shader.TileMode.CLAMP
                    )
                }
            }
            if (norm > 0.005f) {
                canvas.drawRect(RectF(barLeft + 1f, fillTop, barRight - 1f, barBottom - 1f), fg)
            }

            // Peak-hold readout box underneath each bar (tap individual box to reset)
            val box = RectF(barLeft - 3f, barBottom + 6f, barRight + 3f, barBottom + 6f + readoutH)
            meterReadoutRects[i].set(box.left - 4f, box.top - 4f, box.right + 4f, box.bottom + 4f)
            canvas.drawRect(box, numBg)
            canvas.drawRect(box, borderP)
            numTxt.color = if (i == 1) Color.parseColor("#40C4FF") else Color.parseColor("#FFAB40")
            val holdVal = meterPeakHold[i]
            val valStr = if (holdVal <= -89f) "-∞" else String.format(Locale.US, "%.1f", holdVal)
            canvas.drawText(valStr, box.centerX(), box.centerY() - (nfm.ascent + nfm.descent) * 0.5f, numTxt)
        }
    }
}
