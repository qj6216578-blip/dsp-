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
 * View 2: Modernized Waves PAZ-style Analyzer (dark flat aesthetic, GPU Canvas).
 * Supports pinch-to-zoom on frequency axis, double-tap reset, stereo phase fan w/ Anti-Phase alert,
 * 3 vertical meters (L / L+R / R), and interactive 2x4 control grid.
 */
class PazAnalyzerView(context: Context) : View(context) {
    private val bgPaint = Paint().apply { color = Color.parseColor("#0D1117") }
    private val cardPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#161B22") }
    private val gridPaint = Paint().apply {
        color = Color.parseColor("#212936")
        strokeWidth = 1.5f
        pathEffect = DashPathEffect(floatArrayOf(6f, 6f), 0f)
    }
    private val peakLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 3f
        color = Color.parseColor("#FFAB40")
    }
    private val avgLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 3.5f
        color = Color.parseColor("#29B6F6")
    }
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#9DA7B3")
        typeface = Typeface.MONOSPACE
    }

    private var snap = MeterSnapshot()
    private val localAvg = FloatArray(64) { -90f }
    private val localPeak = FloatArray(64) { -90f }
    private val phaseBinsCount = 32
    private val phaseBins = FloatArray(phaseBinsCount) { 0f }
    private val phaseMaxBins = FloatArray(phaseBinsCount) { 0f }

    // 2x4 control states (modernized Waves PAZ layout)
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
        val alpha = if (fastResponse) 0.65f else 0.25f
        for (i in 0 until 64) {
            val wOffset = if (weightA) aWeightOffset(i) else 0f
            val vAvg = (m.spectrumAvg[i] + wOffset).coerceIn(-90f, 6f)
            val vMax = (m.spectrumMax[i] + wOffset).coerceIn(-90f, 6f)
            localAvg[i] = localAvg[i] * (1f - alpha) + vAvg * alpha
            if (peakHold) {
                localPeak[i] = max(localPeak[i], vMax)
            } else {
                localPeak[i] = max(vMax, localPeak[i] - 0.6f)
            }
        }
        // Update Waves PAZ Position-style angular energy distribution (-90..+90 deg)
        val energy = ((m.rmsM + 60f) / 60f).coerceIn(0f, 1f)
        val bal = ((m.rmsR - m.rmsL) / 18f).coerceIn(-0.85f, 0.85f)
        val centerIdx = (bal * 0.5f + 0.5f) * (phaseBinsCount - 1)
        val spreadBins = (1.6f + m.stereoWidth.coerceIn(0f, 1f) * 10.5f)
        val phaseAlpha = if (fastResponse) 0.55f else 0.25f
        for (b in 0 until phaseBinsCount) {
            val d = (b - centerIdx) / spreadBins
            val target = if (energy > 0.01f) {
                (energy * kotlin.math.exp((-0.5f * d * d).toDouble()).toFloat()).coerceIn(0f, 1f)
            } else 0f
            phaseBins[b] = phaseBins[b] * (1f - phaseAlpha) + target * phaseAlpha
            if (peakHold) {
                phaseMaxBins[b] = max(phaseMaxBins[b], phaseBins[b])
            } else {
                phaseMaxBins[b] = max(phaseBins[b], phaseMaxBins[b] - 0.012f)
            }
        }
        invalidate()
    }

    private fun aWeightOffset(band: Int): Float {
        // Light perceptual tilt approximating A-weighting on low bands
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
                        5 -> { localPeak.fill(-90f); phaseMaxBins.fill(0f) }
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

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val w = width.toFloat()
        val h = height.toFloat()
        canvas.drawRect(0f, 0f, w, h, bgPaint)

        val pad = 16f
        val ctrlH = min(130f, h * 0.16f)
        val bodyH = h - ctrlH - pad * 3

        // 1) Full-width Spectrum area (top 58% of body)
        val specH = bodyH * 0.58f
        val specRect = RectF(pad, pad, w - pad, pad + specH)
        canvas.drawRoundRect(specRect, 14f, 14f, cardPaint)
        drawSpectrum(canvas, specRect)

        // Bottom row: Phase fan (left) + 3 vertical level meters (right, exact same height)
        val bottomTop = specRect.bottom + pad
        val bottomBottom = pad + bodyH
        val fanW = (w - pad * 3) * 0.71f
        val fanRect = RectF(pad, bottomTop, pad + fanW, bottomBottom)
        canvas.drawRoundRect(fanRect, 14f, 14f, cardPaint)
        drawPhaseFan(canvas, fanRect)

        val metersLeft = fanRect.right + pad
        val meterRect = RectF(metersLeft, bottomTop, w - pad, bottomBottom)
        canvas.drawRoundRect(meterRect, 14f, 14f, cardPaint)
        drawThreeMeters(canvas, meterRect)

        // 4) 2x4 Control grid at bottom
        val gridTop = pad * 2 + bodyH
        val bw = (w - pad * 5) / 4f
        val bh = (ctrlH - pad * 0.6f) / 2f
        val btnTextPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textAlign = Paint.Align.CENTER
            textSize = min(28f, bh * 0.42f)
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
        }
        for (i in 0 until 8) {
            val row = i / 4
            val col = i % 4
            val l = pad + col * (bw + pad)
            val t = gridTop + row * (bh + pad * 0.6f)
            val r = RectF(l, t, l + bw, t + bh)
            btnRects[i].set(r)
            val active = isButtonActive(i)
            val bp = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = if (active) Color.parseColor("#1F6FEB") else Color.parseColor("#21262D")
            }
            canvas.drawRoundRect(r, 12f, 12f, bp)
            btnTextPaint.color = if (active) Color.WHITE else Color.parseColor("#C9D1D9")
            canvas.drawText(btnLabels[i], r.centerX(), r.centerY() + btnTextPaint.textSize * 0.34f, btnTextPaint)
        }
    }

    private fun drawSpectrum(canvas: Canvas, rect: RectF) {
        val inner = RectF(rect.left + 40f, rect.top + 18f, rect.right - 16f, rect.bottom - 30f)
        textPaint.textSize = 20f
        textPaint.textAlign = Paint.Align.RIGHT
        val dbLevels = floatArrayOf(0f, -12f, -24f, -36f, -48f, -60f)
        for (db in dbLevels) {
            val y = inner.top + ((0f - db) / 66f) * inner.height()
            canvas.drawLine(inner.left, y, inner.right, y, gridPaint)
            canvas.drawText("${db.toInt()}", inner.left - 6f, y + 6f, textPaint)
        }

        // Log freq labels
        val freqs = arrayOf("30", "100", "300", "1k", "3k", "10k", "18k")
        textPaint.textAlign = Paint.Align.CENTER
        for (i in freqs.indices) {
            val x = inner.left + (i.toFloat() / (freqs.size - 1)) * inner.width()
            canvas.drawLine(x, inner.top, x, inner.bottom, gridPaint)
            canvas.drawText(freqs[i], x, inner.bottom + 22f, textPaint)
        }

        canvas.save()
        canvas.clipRect(inner)
        val visibleBands = max(16, (64f / zoomScale).toInt())
        val avgPath = Path()
        val fillPath = Path()
        val maxPath = Path()

        for (i in 0 until visibleBands) {
            val x = inner.left + (i.toFloat() / (visibleBands - 1)) * inner.width()
            val yAvg = inner.top + ((0f - localAvg[i].coerceIn(-66f, 0f)) / 66f) * inner.height()
            val yMax = inner.top + ((0f - localPeak[i].coerceIn(-66f, 0f)) / 66f) * inner.height()
            if (i == 0) {
                avgPath.moveTo(x, yAvg)
                fillPath.moveTo(x, inner.bottom)
                fillPath.lineTo(x, yAvg)
                maxPath.moveTo(x, yMax)
            } else {
                avgPath.lineTo(x, yAvg)
                fillPath.lineTo(x, yAvg)
                maxPath.lineTo(x, yMax)
            }
        }
        fillPath.lineTo(inner.right, inner.bottom)
        fillPath.close()

        fillPaint.shader = LinearGradient(
            0f, inner.top, 0f, inner.bottom,
            Color.parseColor("#6629B6F6"), Color.parseColor("#0A29B6F6"),
            Shader.TileMode.CLAMP
        )
        canvas.drawPath(fillPath, fillPaint)
        canvas.drawPath(avgPath, avgLinePaint)
        if (showMax) canvas.drawPath(maxPath, peakLinePaint)
        canvas.restore()

        if (zoomScale > 1.05f) {
            textPaint.textAlign = Paint.Align.RIGHT
            canvas.drawText(String.format(Locale.US, "ZOOM %.1fx (双击重置)", zoomScale), inner.right - 6f, inner.top + 20f, textPaint)
        }
    }

    private fun drawPhaseFan(canvas: Canvas, rect: RectF) {
        val cx = rect.centerX()
        val bottom = rect.bottom - 30f
        val availH = (bottom - (rect.top + 38f)).coerceAtLeast(40f)
        val availW = (rect.width() * 0.43f).coerceAtLeast(40f)
        val fanR = min(availW, availH)

        // Subtle dark graticule backplate arcs (25%, 50%, 75%, 100%)
        val ringPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = 1.5f
            color = Color.parseColor("#2A3444")
        }
        val dashPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = 1.2f
            color = Color.parseColor("#212936")
            pathEffect = DashPathEffect(floatArrayOf(5f, 5f), 0f)
        }
        val ringFracs = floatArrayOf(0.25f, 0.50f, 0.75f, 1.0f)
        for (i in ringFracs.indices) {
            val r = fanR * ringFracs[i]
            val rr = RectF(cx - r, bottom - r, cx + r, bottom + r)
            canvas.drawArc(rr, 180f, 180f, i == ringFracs.lastIndex, if (i == ringFracs.lastIndex) ringPaint else dashPaint)
        }

        // Anti-phase outer zones subtle tint when wide/out-of-phase
        val antiPhase = snap.phaseCorr < -0.15f
        if (antiPhase) {
            val warnZone = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                style = Paint.Style.FILL
                color = Color.parseColor("#24FF5252")
            }
            val outerRect = RectF(cx - fanR, bottom - fanR, cx + fanR, bottom + fanR)
            canvas.drawArc(outerRect, 180f, 45f, true, warnZone)
            canvas.drawArc(outerRect, 315f, 45f, true, warnZone)
        }

        // Radial angle lines: -90(L), -60, -45, -30, 0(C), +30, +45, +60, +90(R)
        val anglesDeg = floatArrayOf(-90f, -60f, -45f, -30f, 0f, 30f, 45f, 60f, 90f)
        val angleLabels = mapOf(-90f to "L", -45f to "-45°", 0f to "C", 45f to "+45°", 90f to "R")
        val lblPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#8B949E")
            textAlign = Paint.Align.CENTER
            textSize = 18f
            typeface = Typeface.MONOSPACE
        }
        for (deg in anglesDeg) {
            val rad = (270f + deg) * (PI / 180.0)
            val ex = cx + cos(rad).toFloat() * fanR
            val ey = bottom + sin(rad).toFloat() * fanR
            val isMajor = (deg == -90f || deg == -45f || deg == 0f || deg == 45f || deg == 90f)
            canvas.drawLine(cx, bottom, ex, ey, if (isMajor) ringPaint else dashPaint)
            val txt = angleLabels[deg]
            if (txt != null) {
                val lr = fanR + 18f
                val lx = cx + cos(rad).toFloat() * lr
                val ly = bottom + sin(rad).toFloat() * lr + (if (deg == 0f) 4f else 6f)
                canvas.drawText(txt, lx, ly, lblPaint)
            }
        }

        // Active stereo energy fan curve (32 angular bins, smooth PAZ Position silhouette)
        val livePath = Path()
        livePath.moveTo(cx, bottom)
        for (b in 0 until phaseBinsCount) {
            val t = b.toFloat() / (phaseBinsCount - 1)
            val deg = -90f + t * 180f
            val rad = (270f + deg) * (PI / 180.0)
            val r = (phaseBins[b].coerceIn(0f, 1f) * fanR).coerceAtLeast(if (phaseBins[b] > 0.01f) 3f else 0f)
            val px = cx + cos(rad).toFloat() * r
            val py = bottom + sin(rad).toFloat() * r
            livePath.lineTo(px, py)
        }
        livePath.lineTo(cx, bottom)
        livePath.close()

        val liveFill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = if (antiPhase) Color.parseColor("#88FF5252") else Color.parseColor("#6600E676")
        }
        val liveStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = 2.6f
            color = if (antiPhase) Color.parseColor("#FF5252") else Color.parseColor("#00E676")
        }
        canvas.drawPath(livePath, liveFill)
        canvas.drawPath(livePath, liveStroke)

        // Yellow/amber peak memory contour line (matching spectrum Show Max!)
        if (showMax) {
            val maxPath = Path()
            var started = false
            for (b in 0 until phaseBinsCount) {
                val t = b.toFloat() / (phaseBinsCount - 1)
                val deg = -90f + t * 180f
                val rad = (270f + deg) * (PI / 180.0)
                val r = phaseMaxBins[b].coerceIn(0f, 1f) * fanR
                val px = cx + cos(rad).toFloat() * r
                val py = bottom + sin(rad).toFloat() * r
                if (!started) {
                    maxPath.moveTo(px, py)
                    started = true
                } else {
                    maxPath.lineTo(px, py)
                }
            }
            val maxStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                style = Paint.Style.STROKE
                strokeWidth = 2.4f
                color = Color.parseColor("#FFAB40")
            }
            canvas.drawPath(maxPath, maxStroke)
        }

        textPaint.textAlign = Paint.Align.LEFT
        textPaint.textSize = 20f
        canvas.drawText(String.format(Locale.US, "PHASE %+.2f", snap.phaseCorr), rect.left + 14f, rect.top + 26f, textPaint)

        if (antiPhase) {
            val warnPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#FF5252")
                textAlign = Paint.Align.RIGHT
                textSize = 20f
                typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
            }
            canvas.drawText("ANTI PHASE!", rect.right - 14f, rect.top + 26f, warnPaint)
        }
    }

    private fun drawThreeMeters(canvas: Canvas, rect: RectF) {
        val labels = arrayOf("L", "L+R", "R")
        val vals = floatArrayOf(snap.rmsL, snap.rmsM, snap.rmsR)
        val peaks = floatArrayOf(snap.truePeakL, max(snap.truePeakL, snap.truePeakR), snap.truePeakR)
        val scaleW = 30f
        val innerLeft = rect.left + scaleW
        val colW = (rect.width() - scaleW - 6f) / 3f
        val barTop = rect.top + 22f
        val barBottom = rect.bottom - 30f
        val barH = barBottom - barTop

        textPaint.textAlign = Paint.Align.RIGHT
        textPaint.textSize = 15f
        for (db in intArrayOf(0, -12, -24, -36, -48, -60)) {
            val y = barTop + ((0f - db) / 60f) * barH
            canvas.drawText("$db", innerLeft - 4f, y + 5f, textPaint)
        }

        textPaint.textAlign = Paint.Align.CENTER
        textPaint.textSize = 17f
        for (i in 0 until 3) {
            val cx = innerLeft + colW * (i + 0.5f)
            val bw = colW * 0.58f
            val bg = RectF(cx - bw / 2f, barTop, cx + bw / 2f, barBottom)
            val trackP = Paint().apply { color = Color.parseColor("#0B0E14") }
            canvas.drawRoundRect(bg, 6f, 6f, trackP)

            val norm = ((vals[i] - (-60f)) / 60f).coerceIn(0f, 1f)
            val fillTop = barBottom - norm * barH
            val barColor = when {
                peaks[i] > -0.3f -> Color.parseColor("#FF5252")
                vals[i] > -9f -> Color.parseColor("#FFB300")
                else -> Color.parseColor("#00E676")
            }
            val fg = Paint().apply { color = barColor }
            canvas.drawRoundRect(RectF(bg.left, fillTop, bg.right, barBottom), 6f, 6f, fg)

            val pkNorm = ((peaks[i] - (-60f)) / 60f).coerceIn(0f, 1f)
            val pkY = barBottom - pkNorm * barH
            val pkP = Paint().apply { color = Color.WHITE; strokeWidth = 3f }
            canvas.drawLine(bg.left, pkY, bg.right, pkY, pkP)

            canvas.drawText(labels[i], cx, rect.bottom - 12f, textPaint)
        }
    }
}
