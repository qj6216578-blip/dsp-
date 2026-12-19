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
    private val sweepPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#E6EDF3")
        typeface = Typeface.MONOSPACE
    }
    private val subPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#8B949E")
    }
    private val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#0D1117")
    }

    private val historyCount = 120
    private val historyLufs = FloatArray(historyCount) { -70f }
    private var historyIdx = 0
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
        historyLufs.fill(-70f)
        historyIdx = 0
        invalidate()
    }

    fun update(m: MeterSnapshot) {
        snap = m
        historyLufs[historyIdx] = m.momentaryLufs
        historyIdx = (historyIdx + 1) % historyCount
        invalidate()
    }

    private fun lufsToRadius(lufs: Float, maxR: Float): Float {
        val norm = ((lufs - (-42f)) / (0f - (-42f))).coerceIn(0.05f, 1.0f)
        return norm * maxR
    }

    private fun colorForLufs(lufs: Float): Int = when {
        lufs >= -3f -> Color.parseColor("#FF5252")
        lufs >= targetLufs + 2f -> Color.parseColor("#FFB300")
        lufs >= targetLufs - 8f -> Color.parseColor("#00E676")
        else -> Color.parseColor("#29B6F6")
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val w = width.toFloat()
        val h = height.toFloat()
        canvas.drawRect(0f, 0f, w, h, bgPaint)

        val isLandscape = w > h * 1.15f
        val radarR = if (isLandscape) min(h * 0.43f, w * 0.27f) else min(w * 0.42f, h * 0.31f)
        val cx = if (isLandscape) w * 0.31f else w * 0.5f
        val cy = if (isLandscape) h * 0.50f else h * 0.40f

        // Concentric target rings
        val refs = floatArrayOf(-36f, -23f, -18f, -14f, -6f, 0f)
        subPaint.textSize = radarR * 0.085f
        subPaint.textAlign = Paint.Align.CENTER
        for (db in refs) {
            val r = lufsToRadius(db, radarR)
            ringPaint.color = when (db) {
                targetLufs -> Color.parseColor("#00E676")
                -6f -> Color.parseColor("#4DFFB300")
                0f -> Color.parseColor("#66FF5252")
                else -> Color.parseColor("#253042")
            }
            ringPaint.strokeWidth = if (db == targetLufs) 3.5f else 2f
            canvas.drawCircle(cx, cy, r, ringPaint)
            canvas.drawText("${db.toInt()}", cx, cy - r + subPaint.textSize * 1.1f, subPaint)
        }

        // Crosshairs
        ringPaint.color = Color.parseColor("#1D2532")
        ringPaint.strokeWidth = 1.5f
        canvas.drawLine(cx - radarR, cy, cx + radarR, cy, ringPaint)
        canvas.drawLine(cx, cy - radarR, cx, cy + radarR, ringPaint)

        // Radar sweep history spokes (newest = bright & thick)
        val sweepStroke = max(4f, radarR * 0.042f)
        sweepPaint.strokeWidth = sweepStroke
        for (i in 0 until historyCount) {
            val idx = (historyIdx + i) % historyCount
            val lufs = historyLufs[idx]
            if (lufs <= -69f) continue
            val ageFrac = (i + 1).toFloat() / historyCount
            val angleRad = (i.toFloat() / historyCount) * 2.0 * PI - PI / 2.0
            val rOut = lufsToRadius(lufs, radarR)
            val baseColor = colorForLufs(lufs)
            val alpha = (ageFrac * 220f).toInt().coerceIn(25, 230)
            sweepPaint.color = Color.argb(alpha, Color.red(baseColor), Color.green(baseColor), Color.blue(baseColor))
            val x1 = cx + cos(angleRad).toFloat() * (rOut * 0.18f)
            val y1 = cy + sin(angleRad).toFloat() * (rOut * 0.18f)
            val x2 = cx + cos(angleRad).toFloat() * rOut
            val y2 = cy + sin(angleRad).toFloat() * rOut
            canvas.drawLine(x1, y1, x2, y2, sweepPaint)
        }

        // Current Momentary center badge
        val curColor = colorForLufs(snap.momentaryLufs)
        textPaint.color = curColor
        textPaint.textAlign = Paint.Align.CENTER
        textPaint.textSize = radarR * 0.23f
        val momStr = if (snap.momentaryLufs <= -69f) "--.-" else String.format(Locale.US, "%.1f", snap.momentaryLufs)
        canvas.drawText(momStr, cx, cy + textPaint.textSize * 0.30f, textPaint)
        subPaint.textSize = radarR * 0.095f
        canvas.drawText("LUFS (M)", cx, cy + textPaint.textSize * 0.78f, subPaint)

        // Numeric readout cards (right side in landscape, bottom in portrait)
        val panelLeft = if (isLandscape) w * 0.60f else w * 0.07f
        val panelTop = if (isLandscape) h * 0.14f else cy + radarR + h * 0.05f
        val panelW = if (isLandscape) w * 0.35f else w * 0.86f
        val rowH = if (isLandscape) h * 0.14f else (h - panelTop - 24f) / 4f

        drawMetricRow(canvas, panelLeft, panelTop, panelW, rowH, "SHORT-TERM", fmtLufs(snap.shortTermLufs), "LUFS", Color.parseColor("#4FC3F7"))
        drawMetricRow(canvas, panelLeft, panelTop + rowH, panelW, rowH, "INTEGRATED", fmtLufs(snap.integratedLufs), "LUFS", Color.parseColor("#00E676"))
        drawMetricRow(canvas, panelLeft, panelTop + rowH * 2f, panelW, rowH, "RANGE (LRA)", String.format(Locale.US, "%.1f", snap.lraLu), "LU", Color.parseColor("#FFB300"))
        val tpMax = max(snap.truePeakL, snap.truePeakR)
        val tpColor = if (tpMax > -0.3f) Color.parseColor("#FF5252") else Color.parseColor("#E6EDF3")
        drawMetricRow(canvas, panelLeft, panelTop + rowH * 3f, panelW, rowH, "TRUE PEAK L/R",
            "${fmtDb(snap.truePeakL)} / ${fmtDb(snap.truePeakR)}", "dBTP", tpColor)
    }

    private fun drawMetricRow(canvas: Canvas, x: Float, y: Float, w: Float, h: Float, label: String, value: String, unit: String, valColor: Int) {
        val card = RectF(x, y + 6f, x + w, y + h - 6f)
        val p = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#161B22") }
        canvas.drawRoundRect(card, 16f, 16f, p)

        subPaint.textAlign = Paint.Align.LEFT
        subPaint.textSize = min(34f, h * 0.25f)
        canvas.drawText(label, card.left + 22f, card.centerY() + subPaint.textSize * 0.35f, subPaint)

        textPaint.textAlign = Paint.Align.RIGHT
        textPaint.color = valColor
        textPaint.textSize = min(48f, h * 0.38f)
        canvas.drawText("$value $unit", card.right - 22f, card.centerY() + textPaint.textSize * 0.34f, textPaint)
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
                        5 -> localPeak.fill(-90f)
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

        val specW = w * 0.78f - pad
        val metersLeft = specW + pad * 2
        val metersW = w - metersLeft - pad

        // 1) Spectrum area (top 62% of body)
        val specH = bodyH * 0.62f
        val specRect = RectF(pad, pad, pad + specW, pad + specH)
        canvas.drawRoundRect(specRect, 14f, 14f, cardPaint)
        drawSpectrum(canvas, specRect)

        // 2) Stereo Position / Phase fan (bottom 35% of body)
        val fanTop = specRect.bottom + pad
        val fanRect = RectF(pad, fanTop, pad + specW, pad + bodyH)
        canvas.drawRoundRect(fanRect, 14f, 14f, cardPaint)
        drawPhaseFan(canvas, fanRect)

        // 3) 3 Vertical meters (L / L+R / R)
        val meterRect = RectF(metersLeft, pad, metersLeft + metersW, pad + bodyH)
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
        val bottom = rect.bottom - 24f
        val fanR = min(rect.width() * 0.42f, rect.height() * 0.78f)
        val arcRect = RectF(cx - fanR, bottom - fanR, cx + fanR, bottom + fanR)

        val fanStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = 2f
            color = Color.parseColor("#2A3444")
        }
        canvas.drawArc(arcRect, 180f, 180f, true, fanStroke)

        // Highlight anti-phase outer wings in subtle red
        val antiPhase = snap.phaseCorr < -0.15f
        val energy = ((snap.rmsM + 60f) / 60f).coerceIn(0.05f, 1.0f)
        val widthAngle = (snap.stereoWidth * 78f).coerceIn(4f, 82f)
        val fanFill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = if (antiPhase) Color.parseColor("#88FF5252") else Color.parseColor("#7700E676")
        }
        val activeR = fanR * energy
        val activeRect = RectF(cx - activeR, bottom - activeR, cx + activeR, bottom + activeR)
        canvas.drawArc(activeRect, 270f - widthAngle, widthAngle * 2f, true, fanFill)

        textPaint.textAlign = Paint.Align.LEFT
        textPaint.textSize = 22f
        canvas.drawText(String.format(Locale.US, "PHASE %+.2f", snap.phaseCorr), rect.left + 18f, rect.top + 30f, textPaint)

        if (antiPhase) {
            val warnPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#FF5252")
                textAlign = Paint.Align.RIGHT
                textSize = 24f
                typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
            }
            canvas.drawText("ANTI PHASE!", rect.right - 18f, rect.top + 30f, warnPaint)
        }
    }

    private fun drawThreeMeters(canvas: Canvas, rect: RectF) {
        val labels = arrayOf("L", "L+R", "R")
        val vals = floatArrayOf(snap.rmsL, snap.rmsM, snap.rmsR)
        val peaks = floatArrayOf(snap.truePeakL, max(snap.truePeakL, snap.truePeakR), snap.truePeakR)
        val colW = rect.width() / 3f
        val barTop = rect.top + 22f
        val barBottom = rect.bottom - 36f
        val barH = barBottom - barTop

        textPaint.textAlign = Paint.Align.CENTER
        textPaint.textSize = 20f
        for (i in 0 until 3) {
            val cx = rect.left + colW * (i + 0.5f)
            val bw = colW * 0.52f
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
