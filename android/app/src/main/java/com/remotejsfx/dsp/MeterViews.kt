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
    val spectrumMax: FloatArray = FloatArray(64) { -90f }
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
        invalidate()
    }

    fun update(m: MeterSnapshot) {
        snap = m
        val now = System.currentTimeMillis()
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
        invalidate()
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

        // Top clean Momentary readout strip (NEVER overlaps inside the radar circle!)
        val topBarH = if (isLandscape) h * 0.13f else min(86f, h * 0.105f)
        val topCard = RectF(
            if (isLandscape) w * 0.04f else w * 0.06f,
            14f,
            if (isLandscape) w * 0.56f else w * 0.94f,
            topBarH + 6f
        )
        canvas.drawRoundRect(topCard, 14f, 14f, cardPaint)

        val curColor = colorForLufs(snap.momentaryLufs)
        val momStr = if (snap.momentaryLufs <= -69f) "--.-" else String.format(Locale.US, "%.1f", snap.momentaryLufs)
        subPaint.textAlign = Paint.Align.LEFT
        subPaint.textSize = min(28f, topCard.height() * 0.34f)
        canvas.drawText("MOMENTARY", topCard.left + 20f, topCard.centerY() + subPaint.textSize * 0.34f, subPaint)

        textPaint.textAlign = Paint.Align.RIGHT
        textPaint.color = curColor
        textPaint.textSize = min(46f, topCard.height() * 0.58f)
        canvas.drawText("$momStr LUFS", topCard.right - 20f, topCard.centerY() + textPaint.textSize * 0.34f, textPaint)

        // Radar geometry
        val radarTop = topCard.bottom + 14f
        val winBarH = if (isLandscape) 46f else 54f
        val radarR = if (isLandscape) {
            min((h - radarTop - winBarH - 22f) * 0.46f, w * 0.23f)
        } else {
            min(w * 0.41f, h * 0.275f)
        }
        val innerR = radarR * 0.18f
        val cx = if (isLandscape) w * 0.30f else w * 0.50f
        val cy = radarTop + radarR + (if (isLandscape) (h - radarTop - winBarH - 22f - radarR * 2f) * 0.5f else 12f)

        // Subtle radar disc backdrop
        val discBg = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#11161F")
        }
        canvas.drawCircle(cx, cy, radarR, discBg)

        // Crosshairs & 12-o'clock / 30-deg radial guidelines
        for (k in 0 until 12) {
            val ang = k * (PI / 6.0) - PI / 2.0
            val x1 = cx + cos(ang).toFloat() * innerR
            val y1 = cy + sin(ang).toFloat() * innerR
            val x2 = cx + cos(ang).toFloat() * radarR
            val y2 = cy + sin(ang).toFloat() * radarR
            spokePaint.color = if (k % 3 == 0) Color.parseColor("#2A3444") else Color.parseColor("#1B2230")
            canvas.drawLine(x1, y1, x2, y2, spokePaint)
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

        // Concentric scale rings drawn ON TOP of sweep for crisp readability
        val refs = floatArrayOf(-36f, -23f, -18f, -14f, -6f, 0f)
        for (db in refs) {
            val r = lufsToRadius(db, innerR, radarR)
            ringPaint.color = when (db) {
                targetLufs -> Color.parseColor("#00E676")
                -6f -> Color.parseColor("#88FFB300")
                0f -> Color.parseColor("#AAFF5252")
                else -> Color.parseColor("#44526A88")
            }
            ringPaint.strokeWidth = if (db == targetLufs) 2.8f else 1.5f
            canvas.drawCircle(cx, cy, r, ringPaint)
        }

        // Vertically centered crisp scale labels with dark pill backing (zero collision, never crooked)
        subPaint.textSize = max(16f, radarR * 0.082f)
        subPaint.textAlign = Paint.Align.CENTER
        val fm = subPaint.fontMetrics
        val textH = fm.descent - fm.ascent
        for (db in refs) {
            val r = lufsToRadius(db, innerR, radarR)
            val label = "${db.toInt()}"
            val tw = subPaint.measureText(label)
            val ly = cy - r
            val pill = RectF(cx - tw * 0.62f, ly - textH * 0.56f, cx + tw * 0.62f, ly + textH * 0.56f)
            canvas.drawRoundRect(pill, 6f, 6f, pillPaint)
            subPaint.color = when (db) {
                targetLufs -> Color.parseColor("#00E676")
                -6f -> Color.parseColor("#FFB300")
                0f -> Color.parseColor("#FF5252")
                else -> Color.parseColor("#C9D1D9")
            }
            canvas.drawText(label, cx, ly - (fm.ascent + fm.descent) * 0.5f, subPaint)
        }

        // Leading sweep hand (clock needle) showing live position around the circle
        val needleBin = if (latestBin >= 0) latestBin else 0
        val needleRad = (needleBin.toFloat() / bins) * 2.0 * PI - PI / 2.0
        canvas.drawLine(
            cx + cos(needleRad).toFloat() * innerR,
            cy + sin(needleRad).toFloat() * innerR,
            cx + cos(needleRad).toFloat() * radarR,
            cy + sin(needleRad).toFloat() * radarR,
            needlePaint
        )

        // Sweep window selector bar (30s / 1m / 3m / 4m / 6m / 10m) to fit full songs
        val winTop = cy + radarR + 14f
        val barLeft = if (isLandscape) w * 0.04f else w * 0.06f
        val barRight = if (isLandscape) w * 0.56f else w * 0.94f
        val gap = 8f
        val btnW = ((barRight - barLeft) - gap * (windowLabels.size - 1)) / windowLabels.size
        val btnH = 42f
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

        // Numeric readout cards (right side in landscape, bottom in portrait)
        val panelLeft = if (isLandscape) w * 0.60f else w * 0.06f
        val panelTop = if (isLandscape) topCard.top else winTop + btnH + 38f
        val panelW = if (isLandscape) w * 0.36f else w * 0.88f
        val panelAvailH = (h - panelTop - 16f).coerceAtLeast(160f)
        val rowH = panelAvailH / 4f

        drawMetricRow(canvas, panelLeft, panelTop, panelW, rowH, "SHORT-TERM", fmtLufs(snap.shortTermLufs), "LUFS", Color.parseColor("#4FC3F7"))
        drawMetricRow(canvas, panelLeft, panelTop + rowH, panelW, rowH, "INTEGRATED", fmtLufs(snap.integratedLufs), "LUFS", Color.parseColor("#00E676"))
        drawMetricRow(canvas, panelLeft, panelTop + rowH * 2f, panelW, rowH, "RANGE (LRA)", String.format(Locale.US, "%.1f", snap.lraLu), "LU", Color.parseColor("#FFB300"))
        val tpMax = max(snap.truePeakL, snap.truePeakR)
        val tpColor = if (tpMax > -0.3f) Color.parseColor("#FF5252") else Color.parseColor("#E6EDF3")
        drawMetricRow(canvas, panelLeft, panelTop + rowH * 3f, panelW, rowH, "TRUE PEAK L/R",
            "${fmtDb(snap.truePeakL)} / ${fmtDb(snap.truePeakR)}", "dBTP", tpColor)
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

    fun update(m: MeterSnapshot) {
        if (frozen) return
        snap = m
        val alpha = if (fastResponse) 0.65f else 0.28f
        for (i in 0 until 64) {
            val wOffset = if (weightA) aWeightOffset(i) else 0f
            val vAvg = (m.spectrumAvg[i] + wOffset).coerceIn(-85f, 6f)
            val vMax = (m.spectrumMax[i] + wOffset).coerceIn(-85f, 6f)
            localAvg[i] = localAvg[i] * (1f - alpha) + vAvg * alpha
            if (peakHold) {
                localPeak[i] = max(localPeak[i], vMax)
            } else {
                localPeak[i] = max(vMax, localPeak[i] - 0.55f)
            }
        }

        // Update 64-bin Waves PAZ Position polar energy distribution (-90..+90 deg)
        val energy = ((m.rmsM + 80f) / 80f).coerceIn(0f, 1f)
        val bal = ((m.rmsR - m.rmsL) / 14f).coerceIn(-0.85f, 0.85f)
        val width = m.stereoWidth.coerceIn(0f, 1f)
        val antiAmt = ((-m.phaseCorr).coerceIn(0f, 1f))
        val centerIdx = (bal * 0.5f + 0.5f) * (phaseBinsCount - 1)
        val spreadBins = 3.2f + width * 16.0f + antiAmt * 10.0f
        val phaseAlpha = if (fastResponse) 0.60f else 0.30f

        for (b in 0 until phaseBinsCount) {
            val t = b.toFloat() / (phaseBinsCount - 1)
            val deg = -90f + t * 180f // -90=Left Anti-Phase, 0=Center, +90=Right Anti-Phase
            val absDeg = abs(deg)
            val d = (b - centerIdx) / spreadBins
            // Combine main lobe + subtle spiky angular texture from spectrum bands (matching PAZ Position shape)
            val bandEnergy = ((localAvg[b] + 80f) / 80f).coerceIn(0f, 1f)
            val spikeFactor = 0.62f + 0.52f * bandEnergy
            val mainLobe = kotlin.math.exp((-0.5f * d * d).toDouble()).toFloat()
            val antiBoost = if (absDeg > 45f) {
                val sideFrac = ((absDeg - 45f) / 45f).coerceIn(0f, 1f)
                (0.22f * width + 0.78f * antiAmt) * (1f - 0.35f * sideFrac)
            } else 1f
            val target = if (energy > 0.02f) {
                (energy * mainLobe * antiBoost * spikeFactor).coerceIn(0f, 1f)
            } else 0f
            phaseBins[b] = phaseBins[b] * (1f - phaseAlpha) + target * phaseAlpha
            if (peakHold) {
                phaseMaxBins[b] = max(phaseMaxBins[b], phaseBins[b])
            } else {
                phaseMaxBins[b] = max(phaseBins[b], phaseMaxBins[b] - 0.01f)
            }
        }
        invalidate()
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
            for (i in 0 until 8) {
                if (btnRects[i].contains(x, y)) {
                    when (i) {
                        0 -> lfResOn = !lfResOn
                        1 -> weightA = !weightA
                        2 -> frozen = !frozen
                        3 -> showMax = !showMax
                        4 -> peakHold = !peakHold
                        5 -> { localPeak.fill(-85f); phaseMaxBins.fill(0f) }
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

        val pad = 12f
        val ctrlH = min(116f, h * 0.145f)
        val bodyH = h - ctrlH - pad * 3

        // 1) Full-width Waves PAZ Frequency Spectrum (top 54% of body)
        val specH = bodyH * 0.54f
        val specRect = RectF(pad, pad, w - pad, pad + specH)
        drawPazBackdrop(canvas, specRect)
        drawSpectrum(canvas, specRect)

        // 2) Bottom row: PAZ Position semicircle (left 66%) + 3 vertical meters (right 34%, same height)
        val bottomTop = specRect.bottom + pad
        val bottomBottom = pad + bodyH
        val fanW = (w - pad * 3) * 0.66f
        val fanRect = RectF(pad, bottomTop, pad + fanW, bottomBottom)
        drawPazBackdrop(canvas, fanRect)
        drawPhaseFan(canvas, fanRect)

        val meterRect = RectF(fanRect.right + pad, bottomTop, w - pad, bottomBottom)
        val mBg = Paint().apply { color = Color.parseColor("#181C22") }
        canvas.drawRect(meterRect, mBg)
        canvas.drawRect(meterRect, framePaint)
        drawThreeMeters(canvas, meterRect)

        // 3) 2x4 Control grid at bottom
        val gridTop = pad * 2 + bodyH
        val bw = (w - pad * 5) / 4f
        val bh = (ctrlH - pad * 0.6f) / 2f
        val btnTextPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textAlign = Paint.Align.CENTER
            textSize = min(24f, bh * 0.40f)
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
        }
        val bfm = btnTextPaint.fontMetrics
        for (i in 0 until 8) {
            val row = i / 4
            val col = i % 4
            val l = pad + col * (bw + pad)
            val t = gridTop + row * (bh + pad * 0.6f)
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

        // Standard Waves PAZ log frequency axis
        val freqs = arrayOf("8", "16", "31", "62", "125", "250", "500", "1k", "2k", "4k", "8k", "16k")
        textPaint.textAlign = Paint.Align.CENTER
        textPaint.textSize = 16f
        for (i in freqs.indices) {
            val x = inner.left + (i.toFloat() / (freqs.size - 1)) * inner.width()
            canvas.drawLine(x, inner.top, x, inner.bottom, gridBluePaint)
            canvas.drawText(freqs[i], x, inner.bottom + 20f, textPaint)
        }

        // Legend (upper-left, matching PAZ)
        val legPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textSize = 18f
            textAlign = Paint.Align.LEFT
            typeface = Typeface.MONOSPACE
        }
        legPaint.color = Color.parseColor("#FFEE33")
        canvas.drawText("• L+R", inner.left + 12f, inner.top + 22f, legPaint)
        if (showMax) {
            legPaint.color = Color.parseColor("#FF8811")
            canvas.drawText("• Max L+R", inner.left + 12f, inner.top + 46f, legPaint)
        }

        canvas.save()
        canvas.clipRect(inner)
        val visibleBands = max(16, (64f / zoomScale).toInt())
        val avgPath = Path()
        val maxPath = Path()
        for (i in 0 until visibleBands) {
            val x = inner.left + (i.toFloat() / (visibleBands - 1)) * inner.width()
            val yAvg = inner.top + ((0f - localAvg[i].coerceIn(-80f, 0f)) / 80f) * inner.height()
            val yMax = inner.top + ((0f - localPeak[i].coerceIn(-80f, 0f)) / 80f) * inner.height()
            if (i == 0) {
                avgPath.moveTo(x, yAvg)
                maxPath.moveTo(x, yMax)
            } else {
                avgPath.lineTo(x, yAvg)
                maxPath.lineTo(x, yMax)
            }
        }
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

        // Concentric semicircles: blue inside -45..+45 deg, red inside Anti-Phase sectors (-90..-45 and +45..+90)
        val ringFracs = floatArrayOf(0.25f, 0.50f, 0.75f, 1.0f)
        for (i in ringFracs.indices) {
            val r = fanR * ringFracs[i]
            val rr = RectF(cx - r, baseY - r, cx + r, baseY + r)
            // Left Anti-Phase (180..225)
            canvas.drawArc(rr, 180f, 45f, false, gridRedArcPaint)
            // In-Phase Center (225..315)
            canvas.drawArc(rr, 225f, 90f, false, gridBlueArcPaint)
            // Right Anti-Phase (315..360)
            canvas.drawArc(rr, 315f, 45f, false, gridRedArcPaint)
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
        val vals = floatArrayOf(snap.rmsL, snap.rmsM, snap.rmsR)
        val peaks = floatArrayOf(snap.truePeakL, max(snap.truePeakL, snap.truePeakR), snap.truePeakR)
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
            val clipP = Paint().apply {
                color = if (peaks[i] > -0.3f) Color.parseColor("#FF2E2E") else Color.parseColor("#2A0A0A")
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

            // Readout box underneath each bar (-13.5 / -16.0 / -13.5)
            val box = RectF(barLeft - 3f, barBottom + 6f, barRight + 3f, barBottom + 6f + readoutH)
            canvas.drawRect(box, numBg)
            canvas.drawRect(box, borderP)
            numTxt.color = if (i == 1) Color.parseColor("#40C4FF") else Color.parseColor("#FFAB40")
            val valStr = if (vals[i] <= -89f) "-∞" else String.format(Locale.US, "%.1f", vals[i])
            canvas.drawText(valStr, box.centerX(), box.centerY() - (nfm.ascent + nfm.descent) * 0.5f, numTxt)
        }
    }
}
