package com.remotejsfx.dsp

import android.content.Context
import android.content.res.Configuration
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Typeface
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.TextView
import java.util.Locale
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min

class SandboxReverbView(
    context: Context,
    private val onParamsChanged: (FloatArray) -> Unit,
    private val onMaterialsChanged: (Int, Int, Int, Int) -> Unit,
    private val onPolygonChanged: (FloatArray, FloatArray) -> Unit,
    private val onTriggerTest: (Int) -> Unit,
    private val onRequestMetrics: () -> FloatArray?
) : LinearLayout(context) {

    data class RoomPreset(
        val name: String,
        val w: Float, val d: Float, val h: Float,
        val wallMat: Int, val floorMat: Int, val ceilMat: Int, val ceilShape: Int,
        val clutter: Float, val wet: Float
    )

    companion object {
        val MAT_NAMES = arrayOf("瓷砖", "混凝土", "石膏板", "木板", "吸音棉", "地毯帘")
        val CEIL_NAMES = arrayOf("平顶", "人字顶", "单坡顶", "圆拱顶")
        val MIC_NAMES = arrayOf("Binaural", "ORTF", "AB", "XY", "MS", "Mono")
        val PRESETS = arrayOf(
            RoomPreset("小浴室", 2.4f, 2.8f, 2.5f, 0, 0, 0, 0, 0.08f, 0.65f),
            RoomPreset("卧室",   4.0f, 4.8f, 2.8f, 2, 3, 2, 0, 0.38f, 0.45f),
            RoomPreset("客厅",   6.0f, 8.2f, 3.0f, 2, 3, 2, 0, 0.32f, 0.50f),
            RoomPreset("走廊",   2.2f, 18.0f,2.9f, 1, 0, 2, 0, 0.05f, 0.62f),
            RoomPreset("楼梯井", 3.2f, 5.2f, 9.5f, 1, 1, 1, 2, 0.12f, 0.72f),
            RoomPreset("空厂房", 18.0f,24.0f,9.0f, 1, 1, 1, 1, 0.06f, 0.78f)
        )
    }

    // Room & acoustic state
    private var roomW = 5.5f
    private var roomD = 7.0f
    private var roomH = 3.0f
    private var srcX = 2.75f
    private var srcZ = 2.0f
    private var srcY = 1.4f
    private var srcWidth = 1.2f
    private var micX = 2.75f
    private var micZ = 5.0f
    private var micY = 1.5f
    private var micYaw = 0.0f
    private var srcYaw = 0.0f
    private var clutter = 0.20f
    private var wet = 0.55f
    private var dry = 0.85f
    private var sourceMode = 0 // 0=Mono, 1=Stereo L/R
    private var micMode = 0    // 0=Binaural
    private var wallMat = 2
    private var floorMat = 3
    private var ceilMat = 2
    private var ceilShape = 0
    private var activePresetIdx = 2
    // Free-form polygon vertices normalized (0..1) inside W x D
    private val polyPts = mutableListOf(
        Pair(0f, 0f), Pair(1f, 0f), Pair(1f, 1f), Pair(0f, 1f)
    )

    private var metrics = floatArrayOf(0f, 0f, 0f, 0f, 0f, 0f)

    private val blueprintCanvas: BlueprintCanvasView
    private val controlScroll: ScrollView
    private val metricsText: TextView
    private val wallBtn: Button
    private val floorBtn: Button
    private val ceilBtn: Button
    private val shapeBtn: Button
    private val srcMonoBtn: Button
    private val srcStereoBtn: Button
    private val widthRow: LinearLayout
    private val clutterLabel: TextView
    private val clutterSeek: SeekBar
    private val wetLabel: TextView
    private val wetSeek: SeekBar
    private val widthLabel: TextView
    private val widthSeek: SeekBar
    private val presetBtns = mutableListOf<Button>()
    private val micBtns = mutableListOf<Button>()

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density + 0.5f).toInt()

    init {
        orientation = if (resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE)
            HORIZONTAL else VERTICAL
        setBackgroundColor(Color.parseColor("#0B0F14"))

        blueprintCanvas = BlueprintCanvasView(context)

        controlScroll = ScrollView(context).apply {
            setBackgroundColor(Color.parseColor("#0F151D"))
            isFillViewport = false
        }
        val panel = LinearLayout(context).apply {
            orientation = VERTICAL
            setPadding(dp(8), dp(6), dp(8), dp(8))
        }

        // Live acoustic readout
        metricsText = TextView(context).apply {
            textSize = 10.5f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.parseColor("#7DD3FC"))
            setBackgroundColor(Color.parseColor("#111A26"))
            setPadding(dp(8), dp(5), dp(8), dp(5))
            text = "室内沙盒 · 加载中..."
        }
        panel.addView(metricsText, matchWrap(bottom = 6))

        // Presets (2 rows x 3)
        panel.addView(sectionLabel("室内预设"))
        for (r in 0..1) {
            val row = LinearLayout(context).apply { orientation = HORIZONTAL }
            for (c in 0..2) {
                val idx = r * 3 + c
                val b = compactButton(PRESETS[idx].name) {
                    applyPreset(idx)
                }
                presetBtns.add(b)
                row.addView(b, LayoutParams(0, dp(32), 1f).apply {
                    marginEnd = if (c < 2) dp(4) else 0
                    bottomMargin = dp(4)
                })
            }
            panel.addView(row)
        }

        // Test exciters
        panel.addView(sectionLabel("一键试听激发（无需连接电脑）"))
        val excRow = LinearLayout(context).apply { orientation = HORIZONTAL }
        val excNames = arrayOf("拍手", "脉冲", "噪爆", "鼓点")
        for (i in excNames.indices) {
            val b = compactButton(excNames[i], "#1D4ED8") {
                onTriggerTest(i)
            }
            excRow.addView(b, LayoutParams(0, dp(32), 1f).apply {
                marginEnd = if (i < 3) dp(4) else 0
                bottomMargin = dp(6)
            })
        }
        panel.addView(excRow)

        // Source mode
        panel.addView(sectionLabel("声源模式"))
        val srcRow = LinearLayout(context).apply { orientation = HORIZONTAL }
        srcMonoBtn = compactButton("Mono 点声源") {
            sourceMode = 0
            syncSourceButtons()
            pushAll()
        }
        srcStereoBtn = compactButton("Stereo L/R 双声源") {
            sourceMode = 1
            syncSourceButtons()
            pushAll()
        }
        srcRow.addView(srcMonoBtn, LayoutParams(0, dp(30), 1f).apply { marginEnd = dp(4); bottomMargin = dp(4) })
        srcRow.addView(srcStereoBtn, LayoutParams(0, dp(30), 1f).apply { bottomMargin = dp(4) })
        panel.addView(srcRow)

        // Stereo spacing slider
        widthLabel = sliderLabel("L/R 间距: 1.2 m")
        widthSeek = SeekBar(context).apply {
            max = 58 // 0.2 .. 6.0m
            progress = 10
            setOnSeekBarChangeListener(simpleSeek { p ->
                srcWidth = 0.2f + p * 0.1f
                widthLabel.text = String.format(Locale.US, "L/R 间距: %.1f m", srcWidth)
                pushAll()
            })
        }
        widthRow = LinearLayout(context).apply {
            orientation = VERTICAL
            addView(widthLabel)
            addView(widthSeek)
        }
        panel.addView(widthRow)

        // Mic formats (2 rows x 3)
        panel.addView(sectionLabel("拾音制式"))
        for (r in 0..1) {
            val row = LinearLayout(context).apply { orientation = HORIZONTAL }
            for (c in 0..2) {
                val idx = r * 3 + c
                val b = compactButton(MIC_NAMES[idx]) {
                    micMode = idx
                    syncMicButtons()
                    pushAll()
                }
                micBtns.add(b)
                row.addView(b, LayoutParams(0, dp(30), 1f).apply {
                    marginEnd = if (c < 2) dp(4) else 0
                    bottomMargin = dp(4)
                })
            }
            panel.addView(row)
        }

        // Materials & ceiling shape
        panel.addView(sectionLabel("材质与顶型（点击切换）"))
        val matRow1 = LinearLayout(context).apply { orientation = HORIZONTAL }
        wallBtn = compactButton("墙: ${MAT_NAMES[wallMat]}") {}
        wallBtn.setOnClickListener {
            wallMat = (wallMat + 1) % MAT_NAMES.size
            wallBtn.text = "墙: ${MAT_NAMES[wallMat]}"
            pushMaterials()
        }
        floorBtn = compactButton("地: ${MAT_NAMES[floorMat]}") {}
        floorBtn.setOnClickListener {
            floorMat = (floorMat + 1) % MAT_NAMES.size
            floorBtn.text = "地: ${MAT_NAMES[floorMat]}"
            pushMaterials()
        }
        matRow1.addView(wallBtn, LayoutParams(0, dp(30), 1f).apply { marginEnd = dp(4); bottomMargin = dp(4) })
        matRow1.addView(floorBtn, LayoutParams(0, dp(30), 1f).apply { bottomMargin = dp(4) })
        panel.addView(matRow1)

        val matRow2 = LinearLayout(context).apply { orientation = HORIZONTAL }
        ceilBtn = compactButton("顶: ${MAT_NAMES[ceilMat]}") {}
        ceilBtn.setOnClickListener {
            ceilMat = (ceilMat + 1) % MAT_NAMES.size
            ceilBtn.text = "顶: ${MAT_NAMES[ceilMat]}"
            pushMaterials()
        }
        shapeBtn = compactButton("形: ${CEIL_NAMES[ceilShape]}") {}
        shapeBtn.setOnClickListener {
            ceilShape = (ceilShape + 1) % CEIL_NAMES.size
            shapeBtn.text = "形: ${CEIL_NAMES[ceilShape]}"
            pushMaterials()
        }
        matRow2.addView(ceilBtn, LayoutParams(0, dp(30), 1f).apply { marginEnd = dp(4); bottomMargin = dp(6) })
        matRow2.addView(shapeBtn, LayoutParams(0, dp(30), 1f).apply { bottomMargin = dp(6) })
        panel.addView(matRow2)

        // Clutter & Wet sliders
        clutterLabel = sliderLabel("物品复杂度: 20%")
        clutterSeek = SeekBar(context).apply {
            max = 100
            progress = 20
            setOnSeekBarChangeListener(simpleSeek { p ->
                clutter = p / 100f
                clutterLabel.text = "物品复杂度: $p%"
                pushAll()
            })
        }
        panel.addView(clutterLabel)
        panel.addView(clutterSeek)

        wetLabel = sliderLabel("湿声比例: 55%")
        wetSeek = SeekBar(context).apply {
            max = 100
            progress = 55
            setOnSeekBarChangeListener(simpleSeek { p ->
                wet = p / 100f
                wetLabel.text = "湿声比例: $p%"
                pushAll()
            })
        }
        panel.addView(wetLabel)
        panel.addView(wetSeek)

        controlScroll.addView(panel)
        addView(blueprintCanvas)
        addView(controlScroll)
        applyOrientationLayout(resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE)

        syncSourceButtons()
        syncMicButtons()
        applyPreset(2) // default: 客厅
    }

    fun applyOrientationLayout(isLandscape: Boolean) {
        if (isLandscape) {
            orientation = HORIZONTAL
            blueprintCanvas.layoutParams = LayoutParams(0, LayoutParams.MATCH_PARENT, 1.45f)
            controlScroll.layoutParams = LayoutParams(0, LayoutParams.MATCH_PARENT, 1.0f)
        } else {
            orientation = VERTICAL
            blueprintCanvas.layoutParams = LayoutParams(LayoutParams.MATCH_PARENT, 0, 1.15f)
            controlScroll.layoutParams = LayoutParams(LayoutParams.MATCH_PARENT, 0, 1.0f)
        }
        blueprintCanvas.invalidate()
    }

    fun pushStateToNative() {
        pushMaterials()
        pushAll()
    }

    private fun pushPolygon() {
        val xs = FloatArray(polyPts.size) { polyPts[it].first }
        val zs = FloatArray(polyPts.size) { polyPts[it].second }
        onPolygonChanged(xs, zs)
        refreshMetrics()
        blueprintCanvas.invalidate()
    }

    fun applyRemoteParams(arr: FloatArray) {
        if (arr.size < 21) return
        roomW = arr[1].coerceIn(2.0f, 30.0f)
        roomD = arr[2].coerceIn(2.0f, 30.0f)
        roomH = arr[3].coerceIn(2.0f, 15.0f)
        srcX = arr[4].coerceIn(0.25f, roomW - 0.25f)
        srcZ = arr[5].coerceIn(0.25f, roomD - 0.25f)
        srcY = arr[6].coerceIn(0.3f, roomH - 0.25f)
        srcWidth = arr[7].coerceIn(0.2f, 6.0f)
        micX = arr[8].coerceIn(0.25f, roomW - 0.25f)
        micZ = arr[9].coerceIn(0.25f, roomD - 0.25f)
        micY = arr[10].coerceIn(0.3f, roomH - 0.25f)
        micYaw = arr[11]
        clutter = arr[12].coerceIn(0f, 1f)
        wet = arr[13].coerceIn(0f, 1f)
        dry = arr[14].coerceIn(0f, 1f)
        sourceMode = arr[15].toInt().coerceIn(0, 1)
        micMode = arr[16].toInt().coerceIn(0, 5)
        wallMat = arr[17].toInt().coerceIn(0, MAT_NAMES.size - 1)
        floorMat = arr[18].toInt().coerceIn(0, MAT_NAMES.size - 1)
        ceilMat = arr[19].toInt().coerceIn(0, MAT_NAMES.size - 1)
        ceilShape = arr[20].toInt().coerceIn(0, CEIL_NAMES.size - 1)
        if (arr.size >= 54) {
            val pc = arr[21].toInt()
            if (pc in 3..16) {
                polyPts.clear()
                for (i in 0 until pc) {
                    polyPts.add(Pair(arr[22 + i].coerceIn(0f, 1f), arr[38 + i].coerceIn(0f, 1f)))
                }
            }
        }
        if (arr.size >= 55) {
            srcYaw = arr[54]
        }
        wallBtn.text = "墙: ${MAT_NAMES[wallMat]}"
        floorBtn.text = "地: ${MAT_NAMES[floorMat]}"
        ceilBtn.text = "顶: ${MAT_NAMES[ceilMat]}"
        shapeBtn.text = "形: ${CEIL_NAMES[ceilShape]}"
        clutterSeek.progress = (clutter * 100f).toInt()
        wetSeek.progress = (wet * 100f).toInt()
        widthSeek.progress = ((srcWidth - 0.2f) * 10f).toInt().coerceIn(0, 58)
        clutterLabel.text = "物品复杂度: ${(clutter * 100f).toInt()}%"
        wetLabel.text = "湿声比例: ${(wet * 100f).toInt()}%"
        widthLabel.text = String.format(Locale.US, "L/R 间距: %.1f m", srcWidth)
        syncSourceButtons()
        syncMicButtons()
        refreshMetrics()
        blueprintCanvas.invalidate()
    }

    private fun applyPreset(idx: Int) {
        activePresetIdx = idx
        val pr = PRESETS[idx]
        roomW = pr.w
        roomD = pr.d
        roomH = pr.h
        srcX = roomW * 0.5f
        srcZ = roomD * 0.28f
        srcY = min(1.5f, roomH - 0.5f)
        micX = roomW * 0.5f
        micZ = roomD * 0.72f
        micY = min(1.5f, roomH - 0.5f)
        srcWidth = min(1.4f, roomW * 0.42f).coerceAtLeast(0.4f)
        wallMat = pr.wallMat
        floorMat = pr.floorMat
        ceilMat = pr.ceilMat
        ceilShape = pr.ceilShape
        clutter = pr.clutter
        wet = pr.wet

        wallBtn.text = "墙: ${MAT_NAMES[wallMat]}"
        floorBtn.text = "地: ${MAT_NAMES[floorMat]}"
        ceilBtn.text = "顶: ${MAT_NAMES[ceilMat]}"
        shapeBtn.text = "形: ${CEIL_NAMES[ceilShape]}"
        clutterSeek.progress = (clutter * 100f).toInt()
        wetSeek.progress = (wet * 100f).toInt()
        widthSeek.progress = ((srcWidth - 0.2f) * 10f).toInt().coerceIn(0, 58)
        clutterLabel.text = "物品复杂度: ${(clutter * 100f).toInt()}%"
        wetLabel.text = "湿声比例: ${(wet * 100f).toInt()}%"
        widthLabel.text = String.format(Locale.US, "L/R 间距: %.1f m", srcWidth)

        presetBtns.forEachIndexed { i, b ->
            b.setBackgroundColor(Color.parseColor(if (i == idx) "#0284C7" else "#1E293B"))
            b.setTextColor(if (i == idx) Color.WHITE else Color.parseColor("#CBD5E1"))
        }
        pushMaterials()
        pushAll()
    }

    private fun syncSourceButtons() {
        srcMonoBtn.setBackgroundColor(Color.parseColor(if (sourceMode == 0) "#0284C7" else "#1E293B"))
        srcStereoBtn.setBackgroundColor(Color.parseColor(if (sourceMode == 1) "#0284C7" else "#1E293B"))
        widthRow.visibility = if (sourceMode == 1) View.VISIBLE else View.GONE
    }

    private fun syncMicButtons() {
        micBtns.forEachIndexed { i, b ->
            b.setBackgroundColor(Color.parseColor(if (i == micMode) "#0284C7" else "#1E293B"))
            b.setTextColor(if (i == micMode) Color.WHITE else Color.parseColor("#CBD5E1"))
        }
    }

    private fun pushMaterials() {
        onMaterialsChanged(wallMat, floorMat, ceilMat, ceilShape)
        refreshMetrics()
        blueprintCanvas.invalidate()
    }

    private fun pushAll() {
        val arr = floatArrayOf(
            roomW, roomD, roomH,
            srcX, srcZ, srcY, srcWidth,
            micX, micZ, micY, micYaw,
            clutter, wet, dry,
            sourceMode.toFloat(), micMode.toFloat(), srcYaw
        )
        onParamsChanged(arr)
        refreshMetrics()
        blueprintCanvas.invalidate()
    }

    private fun refreshMetrics() {
        val m = onRequestMetrics()
        if (m != null && m.size >= 6) {
            metrics = m
            metricsText.text = String.format(
                Locale.US,
                "%.1f×%.1f×%.1fm | %.0fm³ | RT60 %.2f/%.2fs | 首反 %.1fms | 自由程 %.2fm",
                roomW, roomD, roomH, m[0], m[1], m[2], m[4], m[5]
            )
        }
    }

    private fun sectionLabel(t: String): TextView = TextView(context).apply {
        text = t
        textSize = 10f
        setTextColor(Color.parseColor("#64748B"))
        setPadding(0, dp(3), 0, dp(2))
    }

    private fun sliderLabel(t: String): TextView = TextView(context).apply {
        text = t
        textSize = 10.5f
        typeface = Typeface.MONOSPACE
        setTextColor(Color.parseColor("#94A3B8"))
        setPadding(0, dp(2), 0, 0)
    }

    private fun compactButton(label: String, bgHex: String = "#1E293B", onClick: () -> Unit): Button =
        Button(context).apply {
            text = label
            textSize = 10.5f
            isAllCaps = false
            setTextColor(Color.parseColor("#E2E8F0"))
            setBackgroundColor(Color.parseColor(bgHex))
            setPadding(dp(4), 0, dp(4), 0)
            minimumHeight = 0
            minHeight = 0
            minimumWidth = 0
            minWidth = 0
            setOnClickListener { onClick() }
        }

    private fun matchWrap(bottom: Int = 0) = LayoutParams(
        LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT
    ).apply { bottomMargin = dp(bottom) }

    private fun simpleSeek(onChange: (Int) -> Unit) = object : SeekBar.OnSeekBarChangeListener {
        override fun onProgressChanged(seekBar: SeekBar?, progress: Int, fromUser: Boolean) {
            if (fromUser) onChange(progress)
        }
        override fun onStartTrackingTouch(seekBar: SeekBar?) {}
        override fun onStopTrackingTouch(seekBar: SeekBar?) {}
    }

    // --- Interactive 2D Top-Down Blueprint + Bottom-Left Mini Z Cross-Section ---
    private inner class BlueprintCanvasView(ctx: Context) : View(ctx) {
        private val bgPaint = Paint().apply { color = Color.parseColor("#0B0F14") }
        private val gridPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#132030")
            strokeWidth = 1f
        }
        private val roomFill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = Color.parseColor("#102133")
        }
        private val roomStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            color = Color.parseColor("#38BDF8")
            strokeWidth = 3f
        }
        private val rayPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            color = Color.parseColor("#6638BDF8")
            strokeWidth = 1.6f
            pathEffect = DashPathEffect(floatArrayOf(8f, 6f), 0f)
        }
        private val directPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            color = Color.parseColor("#AAE2E8F0")
            strokeWidth = 1.8f
        }
        private val srcPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#F59E0B")
        }
        private val srcRPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FB7185")
        }
        private val micPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#10B981")
        }
        private val handlePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#38BDF8")
        }
        private val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#E2E8F0")
            textSize = 26f
            typeface = Typeface.MONOSPACE
        }
        private val tinyPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#94A3B8")
            textSize = 21f
            typeface = Typeface.MONOSPACE
        }
        private val profilePath = Path()

        private val roomRect = RectF()
        private var scale = 1f
        private var dragMode = 0 // 0=none, 1=src, 2=mic, 3=resizeCorner, 4=vertex
        private var dragVertexIdx = -1
        private var lastTapMs = 0L
        private var rayPhase = 0f
        private val rayTailPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeCap = Paint.Cap.ROUND
        }
        private val rayDotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
        private val rayRipplePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = 2.4f
        }
        private val animTick = object : Runnable {
            override fun run() {
                if (isAttachedToWindow && visibility == View.VISIBLE) {
                    rayPhase = (rayPhase + 0.015f) % 1.0f
                    invalidate()
                    postDelayed(this, 33L)
                }
            }
        }

        override fun onAttachedToWindow() {
            super.onAttachedToWindow()
            removeCallbacks(animTick)
            post(animTick)
        }

        override fun onDetachedFromWindow() {
            removeCallbacks(animTick)
            super.onDetachedFromWindow()
        }

        override fun onVisibilityChanged(changedView: View, visibility: Int) {
            super.onVisibilityChanged(changedView, visibility)
            removeCallbacks(animTick)
            if (visibility == View.VISIBLE && isAttachedToWindow) post(animTick)
        }
        private var lastTapX = 0f
        private var lastTapY = 0f
        private val roomPolyPath = Path()
        private val vertexPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#38BDF8") }

        private fun computeTransform(w: Float, h: Float) {
            val padL = w * 0.08f
            val padR = w * 0.08f
            val padT = h * 0.14f
            val padB = h * 0.24f
            val availW = max(60f, w - padL - padR)
            val availH = max(60f, h - padT - padB)
            scale = min(availW / roomW, availH / roomD)
            val rw = roomW * scale
            val rd = roomD * scale
            val left = padL + (availW - rw) * 0.5f
            val top = padT + (availH - rd) * 0.5f
            roomRect.set(left, top, left + rw, top + rd)
        }

        private fun wx(x: Float): Float = roomRect.left + x * scale
        private fun wz(z: Float): Float = roomRect.top + z * scale

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val w = width.toFloat()
            val h = height.toFloat()
            canvas.drawRect(0f, 0f, w, h, bgPaint)

            // Engineering grid
            val step = max(28f, min(w, h) / 14f)
            var gx = 0f
            while (gx < w) { canvas.drawLine(gx, 0f, gx, h, gridPaint); gx += step }
            var gy = 0f
            while (gy < h) { canvas.drawLine(0f, gy, w, gy, gridPaint); gy += step }

            computeTransform(w, h)

            // Subtle interior tint by wall material
            val tint = when (wallMat) {
                0 -> "#102838" // tile
                1 -> "#161E29" // concrete
                2 -> "#132234" // plaster
                3 -> "#241B14" // wood
                4 -> "#14241E" // foam
                else -> "#211926" // carpet
            }
            roomFill.color = Color.parseColor(tint)
            roomPolyPath.reset()
            if (polyPts.size >= 3) {
                polyPts.forEachIndexed { i, pt ->
                    val px = roomRect.left + pt.first * roomRect.width()
                    val pz = roomRect.top + pt.second * roomRect.height()
                    if (i == 0) roomPolyPath.moveTo(px, pz) else roomPolyPath.lineTo(px, pz)
                }
                roomPolyPath.close()
                canvas.drawPath(roomPolyPath, roomFill)
            } else {
                canvas.drawRect(roomRect, roomFill)
            }

            // Subtle clutter dots inside room
            if (clutter > 0.05f) {
                val dotCount = (clutter * 28).toInt()
                val dp = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#3364748B") }
                for (i in 0 until dotCount) {
                    val fx = ((i * 73 + 19) % 89) / 100f + 0.055f
                    val fz = ((i * 41 + 37) % 83) / 100f + 0.085f
                    canvas.drawCircle(roomRect.left + fx * roomRect.width(), roomRect.top + fz * roomRect.height(), 5f + (i % 3) * 2.5f, dp)
                }
            }

            if (polyPts.size >= 3) {
                canvas.drawPath(roomPolyPath, roomStroke)
                polyPts.forEach { pt ->
                    val px = roomRect.left + pt.first * roomRect.width()
                    val pz = roomRect.top + pt.second * roomRect.height()
                    canvas.drawCircle(px, pz, 9f, vertexPaint)
                }
            } else {
                canvas.drawRect(roomRect, roomStroke)
            }

            // 1st-order reflection rays from emitter(s) to mic
            val mx = wx(micX)
            val mz = wz(micZ)
            val emitters = if (sourceMode == 1) {
                val hw = srcWidth * 0.5f
                listOf(
                    Triple((srcX - hw).coerceIn(0.2f, roomW - 0.2f), srcZ, "L"),
                    Triple((srcX + hw).coerceIn(0.2f, roomW - 0.2f), srcZ, "R")
                )
            } else {
                listOf(Triple(srcX, srcZ, "S"))
            }

            for ((ex, ez, tag) in emitters) {
                val sx = wx(ex)
                val sz = wz(ez)
                // Direct path
                canvas.drawLine(sx, sz, mx, mz, directPaint)
                // 4 wall specular reflection bounce points via image method
                val bounces = arrayOf(
                    Pair(-ex, ez),
                    Pair(2f * roomW - ex, ez),
                    Pair(ex, -ez),
                    Pair(ex, 2f * roomD - ez)
                )
                for ((ix, iz) in bounces) {
                    val hit = intersectWall(ix, iz, micX, micZ)
                    if (hit != null) {
                        val hx = wx(hit.first)
                        val hz = wz(hit.second)
                        canvas.drawLine(sx, sz, hx, hz, rayPaint)
                        canvas.drawLine(hx, hz, mx, mz, rayPaint)
                    }
                }
                // Source directional emission fan + rotation handle
                val sBaseAng = kotlin.math.atan2(kotlin.math.cos(srcYaw), kotlin.math.sin(srcYaw))
                val sColRgb = if (tag == "R") 0xFB7185 else 0xF59E0B
                drawSector(canvas, sx, sz, sBaseAng, Math.toRadians(52.0).toFloat(), 84f, sColRgb, 0.24f)
                if (tag != "R") {
                    val shx = sx + kotlin.math.cos(sBaseAng) * 84f
                    val shz = sz + kotlin.math.sin(sBaseAng) * 84f
                    rayDotPaint.color = Color.parseColor("#F59E0B")
                    canvas.drawCircle(shx, shz, 11f, rayDotPaint)
                    rayDotPaint.color = Color.parseColor("#0B0F14")
                    canvas.drawCircle(shx, shz, 4.5f, rayDotPaint)
                }
                // Source pin
                val p = if (tag == "R") srcRPaint else srcPaint
                canvas.drawCircle(sx, sz, 18f, p)
                labelPaint.textAlign = Paint.Align.CENTER
                labelPaint.textSize = 22f
                labelPaint.color = Color.parseColor("#0B0F14")
                canvas.drawText(tag, sx, sz + 8f, labelPaint)
            }

            // Real-time animated ray dots with fading tails bouncing off polygon walls
            drawAnimatedRays(canvas, emitters)

            // Mic pickup pattern sectors (accurate per micMode) + rotation handle
            drawMicPattern(canvas, mx, mz, micYaw, micMode)

            // Mic pin
            canvas.drawCircle(mx, mz, 20f, micPaint)
            labelPaint.textAlign = Paint.Align.CENTER
            labelPaint.textSize = 22f
            labelPaint.color = Color.parseColor("#0B0F14")
            canvas.drawText("M", mx, mz + 8f, labelPaint)

            // Resize handle at bottom-right corner
            canvas.drawRect(roomRect.right - 14f, roomRect.bottom - 14f, roomRect.right + 10f, roomRect.bottom + 10f, handlePaint)

            // Top-left blueprint caption
            tinyPaint.textAlign = Paint.Align.LEFT
            tinyPaint.color = Color.parseColor("#7DD3FC")
            canvas.drawText(
                String.format(Locale.US, "2D 蓝图 %.1f×%.1fm (双击墙加点 / 双击点删点 / 拖 S·M·角)", roomW, roomD),
                18f, 32f, tinyPaint
            )
            tinyPaint.color = Color.parseColor("#94A3B8")
            val dist = hypot(srcX - micX, srcZ - micZ)
            canvas.drawText(
                String.format(Locale.US, "直达距 %.2fm · 制式 %s · 墙:%s", dist, MIC_NAMES[micMode], MAT_NAMES[wallMat]),
                18f, 58f, tinyPaint
            )

            // Bottom-left mini Z cross-section profile
            drawCrossSection(canvas, 18f, h - 118f, min(220f, w * 0.36f), 98f)
        }

        private fun drawSector(
            canvas: Canvas, cx: Float, cy: Float, centerAng: Float,
            halfSpread: Float, radius: Float, rgb: Int, fillAlpha: Float
        ) {
            val path = Path()
            path.moveTo(cx, cy)
            val segs = 16
            for (i in 0..segs) {
                val a = centerAng - halfSpread + 2f * halfSpread * (i.toFloat() / segs)
                path.lineTo(cx + kotlin.math.cos(a) * radius, cy + kotlin.math.sin(a) * radius)
            }
            path.close()
            val fa = (fillAlpha * 255f).toInt().coerceIn(0, 255)
            val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = (fa shl 24) or rgb
                style = Paint.Style.FILL
            }
            val sa = (min(1f, fillAlpha * 2.8f) * 255f).toInt().coerceIn(0, 255)
            val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = (sa shl 24) or rgb
                style = Paint.Style.STROKE
                strokeWidth = 2.4f
            }
            canvas.drawPath(path, fill)
            canvas.drawPath(path, stroke)
        }

        private fun drawMicPattern(canvas: Canvas, mx: Float, mz: Float, yaw: Float, mode: Int) {
            val fwd = kotlin.math.atan2(-kotlin.math.cos(yaw), -kotlin.math.sin(yaw))
            val right = fwd + (Math.PI / 2.0).toFloat()
            val colL = 0x22D3EE
            val colR = 0x10B981
            val colMid = 0x34D399
            val R = 88f

            when (mode) {
                0 -> { // Binaural: dual side ear lobes (±90°)
                    drawSector(canvas, mx, mz, fwd - (Math.PI / 2.0).toFloat(), Math.toRadians(52.0).toFloat(), R * 0.85f, colL, 0.22f)
                    drawSector(canvas, mx, mz, fwd + (Math.PI / 2.0).toFloat(), Math.toRadians(52.0).toFloat(), R * 0.85f, colR, 0.22f)
                }
                1 -> { // ORTF: spaced cardioids angled ±55°
                    val off = 14f
                    drawSector(canvas, mx - kotlin.math.cos(right) * off, mz - kotlin.math.sin(right) * off, fwd - Math.toRadians(55.0).toFloat(), Math.toRadians(48.0).toFloat(), R * 0.92f, colL, 0.22f)
                    drawSector(canvas, mx + kotlin.math.cos(right) * off, mz + kotlin.math.sin(right) * off, fwd + Math.toRadians(55.0).toFloat(), Math.toRadians(48.0).toFloat(), R * 0.92f, colR, 0.22f)
                }
                2 -> { // AB: spaced omni circles
                    val off = 24f; val orad = 46f
                    val fl = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = (0x2E shl 24) or colL; style = Paint.Style.FILL }
                    val sl = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = (0xA8 shl 24) or colL; style = Paint.Style.STROKE; strokeWidth = 2.4f }
                    val fr = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = (0x2E shl 24) or colR; style = Paint.Style.FILL }
                    val sr = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = (0xA8 shl 24) or colR; style = Paint.Style.STROKE; strokeWidth = 2.4f }
                    val lx = mx - kotlin.math.cos(right) * off; val lz = mz - kotlin.math.sin(right) * off
                    val rx = mx + kotlin.math.cos(right) * off; val rz = mz + kotlin.math.sin(right) * off
                    canvas.drawCircle(lx, lz, orad, fl); canvas.drawCircle(lx, lz, orad, sl)
                    canvas.drawCircle(rx, rz, orad, fr); canvas.drawCircle(rx, rz, orad, sr)
                }
                3 -> { // XY: crossed coincident cardioids (±45°)
                    drawSector(canvas, mx, mz, fwd - Math.toRadians(45.0).toFloat(), Math.toRadians(46.0).toFloat(), R, colL, 0.24f)
                    drawSector(canvas, mx, mz, fwd + Math.toRadians(45.0).toFloat(), Math.toRadians(46.0).toFloat(), R, colR, 0.24f)
                }
                4 -> { // MS: forward cardioid Mid + side figure-8 lobes
                    drawSector(canvas, mx, mz, fwd, Math.toRadians(52.0).toFloat(), R, colMid, 0.24f)
                    drawSector(canvas, mx, mz, fwd - (Math.PI / 2.0).toFloat(), Math.toRadians(34.0).toFloat(), R * 0.78f, colL, 0.19f)
                    drawSector(canvas, mx, mz, fwd + (Math.PI / 2.0).toFloat(), Math.toRadians(34.0).toFloat(), R * 0.78f, colR, 0.19f)
                }
                else -> { // Mono: single forward cardioid
                    drawSector(canvas, mx, mz, fwd, Math.toRadians(58.0).toFloat(), R, colMid, 0.26f)
                }
            }

            // Forward rotation handle dot
            val hx = mx + kotlin.math.cos(fwd) * R
            val hz = mz + kotlin.math.sin(fwd) * R
            rayDotPaint.color = Color.parseColor("#34D399")
            canvas.drawCircle(hx, hz, 11f, rayDotPaint)
            rayDotPaint.color = Color.parseColor("#0B0F14")
            canvas.drawCircle(hx, hz, 4.5f, rayDotPaint)
        }

        private fun drawAnimatedRays(canvas: Canvas, emitters: List<Triple<Float, Float, String>>) {
            val nPoly = polyPts.size
            if (nPoly < 3 || roomRect.width() < 20f || roomRect.height() < 20f) return
            val W = roomW
            val D = roomD
            val numRays = if (emitters.size > 1) 10 else 16
            val roomSpan = max(W, D)
            val maxDist = (roomSpan * 2.35f).coerceIn(6f, 36f)
            val tailLen = (roomSpan * 0.52f).coerceIn(1.4f, 6.5f)
            val sHead = rayPhase * maxDist
            val sTail = sHead - tailLen

            for ((ex0, ez0, tag) in emitters) {
                val dirColor = if (tag == "R") 0xFB7185 else 0xF59E0B
                val refColor = 0x38BDF8

                for (r in 0 until numRays) {
                    val baseAim = kotlin.math.atan2(kotlin.math.cos(srcYaw), kotlin.math.sin(srcYaw))
                    val spread = Math.toRadians(52.0).toFloat()
                    val frac = if (numRays > 1) (r.toFloat() / (numRays - 1) - 0.5f) else 0f
                    val angle = if (r % 5 == 0) baseAim + frac * (2.0 * Math.PI).toFloat()
                                else baseAim + frac * spread * 2f
                    var ox = ex0
                    var oz = ez0
                    var dx = kotlin.math.cos(angle)
                    var dz = kotlin.math.sin(angle)
                    var distSoFar = 0f

                    var bounce = 0
                    while (bounce < 3 && distSoFar < maxDist) {
                        var bestT = 1e9f
                        var hitNx = 0f
                        var hitNz = 0f
                        for (i in 0 until nPoly) {
                            val j = (i + 1) % nPoly
                            val ax = polyPts[i].first * W
                            val az = polyPts[i].second * D
                            val bx = polyPts[j].first * W
                            val bz = polyPts[j].second * D
                            val ex = bx - ax
                            val ez = bz - az
                            val denom = dx * ez - dz * ex
                            if (kotlin.math.abs(denom) < 1e-5f) continue
                            val qx = ax - ox
                            val qz = az - oz
                            val t = (qx * ez - qz * ex) / denom
                            val u = (qx * dz - qz * dx) / denom
                            if (t > 1e-3f && t < bestT && u >= 0f && u <= 1f) {
                                bestT = t
                                val elen = hypot(ex, ez)
                                if (elen > 1e-5f) {
                                    hitNx = -ez / elen
                                    hitNz = ex / elen
                                }
                            }
                        }
                        if (bestT > 1e8f) break

                        val nx = ox + dx * bestT
                        val nz = oz + dz * bestT
                        val d0 = distSoFar
                        val d1 = distSoFar + bestT
                        val baseRgb = if (bounce == 0) dirColor else refColor
                        val bounceAtt = when (bounce) { 0 -> 1.0f; 1 -> 0.78f; else -> 0.52f }

                        // Expanding ripple ring when ray hits a wall
                        if (bounce < 2 && sHead >= d1 && sHead <= d1 + tailLen * 0.45f) {
                            val k = (sHead - d1) / (tailLen * 0.45f)
                            val rad = 5f + k * 16f
                            val a = ((1f - k) * 0.65f * 255f).toInt().coerceIn(0, 255)
                            rayRipplePaint.color = (a shl 24) or refColor
                            canvas.drawCircle(wx(nx), wz(nz), rad, rayRipplePaint)
                        }

                        // Fading tail segments along this wall-to-wall path
                        val ov0 = max(d0, sTail)
                        val ov1 = min(d1, sHead)
                        if (ov1 > ov0 && bestT > 1e-4f) {
                            val steps = 6
                            for (st in 0 until steps) {
                                val sa = ov0 + (ov1 - ov0) * (st.toFloat() / steps)
                                val sb = ov0 + (ov1 - ov0) * ((st + 1).toFloat() / steps)
                                val fa = (sa - d0) / bestT
                                val fb = (sb - d0) / bestT
                                val life = ((sb - sTail) / tailLen).coerceIn(0f, 1f)
                                val a = (life * life * bounceAtt * 0.88f * 255f).toInt().coerceIn(0, 255)
                                rayTailPaint.color = (a shl 24) or baseRgb
                                rayTailPaint.strokeWidth = 2.0f + life * 3.4f
                                canvas.drawLine(
                                    wx(ox + (nx - ox) * fa), wz(oz + (nz - oz) * fa),
                                    wx(ox + (nx - ox) * fb), wz(oz + (nz - oz) * fb),
                                    rayTailPaint
                                )
                            }
                        }

                        // Glowing dot head
                        if (sHead >= d0 && sHead <= d1 && bestT > 1e-4f) {
                            val fh = (sHead - d0) / bestT
                            val hx = wx(ox + (nx - ox) * fh)
                            val hz = wz(oz + (nz - oz) * fh)
                            val ha = (0.34f * bounceAtt * 255f).toInt().coerceIn(0, 255)
                            rayDotPaint.color = (ha shl 24) or baseRgb
                            canvas.drawCircle(hx, hz, 11f, rayDotPaint)
                            val wa = (0.94f * bounceAtt * 255f).toInt().coerceIn(0, 255)
                            rayDotPaint.color = (wa shl 24) or 0xFFFFFF
                            canvas.drawCircle(hx, hz, 4.5f, rayDotPaint)
                        }

                        // Specular reflection
                        if (dx * hitNx + dz * hitNz > 0f) { hitNx = -hitNx; hitNz = -hitNz }
                        val ndot = dx * hitNx + dz * hitNz
                        dx -= 2f * ndot * hitNx
                        dz -= 2f * ndot * hitNz
                        ox = nx + hitNx * 1e-3f
                        oz = nz + hitNz * 1e-3f
                        distSoFar = d1
                        bounce++
                    }
                }
            }
        }

        private fun drawCrossSection(canvas: Canvas, x: Float, y: Float, pw: Float, ph: Float) {
            val box = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#DD0F172A")
                style = Paint.Style.FILL
            }
            val border = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.parseColor("#475569")
                style = Paint.Style.STROKE
                strokeWidth = 1.5f
            }
            canvas.drawRect(x, y, x + pw, y + ph, box)
            canvas.drawRect(x, y, x + pw, y + ph, border)

            val ix = x + 12f
            val iw = pw - 24f
            val baseY = y + ph - 16f
            val wallTopY = y + 32f
            val peakY = y + 18f

            profilePath.reset()
            profilePath.moveTo(ix, baseY)
            when (ceilShape) {
                0 -> { // flat
                    profilePath.lineTo(ix, wallTopY)
                    profilePath.lineTo(ix + iw, wallTopY)
                }
                1 -> { // gable
                    profilePath.lineTo(ix, wallTopY + 6f)
                    profilePath.lineTo(ix + iw * 0.5f, peakY)
                    profilePath.lineTo(ix + iw, wallTopY + 6f)
                }
                2 -> { // slope
                    profilePath.lineTo(ix, peakY)
                    profilePath.lineTo(ix + iw, wallTopY + 10f)
                }
                else -> { // vault
                    profilePath.lineTo(ix, wallTopY + 10f)
                    profilePath.quadTo(ix + iw * 0.5f, peakY - 8f, ix + iw, wallTopY + 10f)
                }
            }
            profilePath.lineTo(ix + iw, baseY)
            profilePath.close()
            canvas.drawPath(profilePath, roomStroke)

            // Source & mic elevation dots
            val szNorm = (srcZ / roomD).coerceIn(0.08f, 0.92f)
            val mzNorm = (micZ / roomD).coerceIn(0.08f, 0.92f)
            val syNorm = (srcY / roomH).coerceIn(0.1f, 0.85f)
            val myNorm = (micY / roomH).coerceIn(0.1f, 0.85f)
            canvas.drawCircle(ix + szNorm * iw, baseY - syNorm * (baseY - wallTopY), 5f, srcPaint)
            canvas.drawCircle(ix + mzNorm * iw, baseY - myNorm * (baseY - wallTopY), 5f, micPaint)

            tinyPaint.textAlign = Paint.Align.LEFT
            tinyPaint.textSize = 18f
            tinyPaint.color = Color.parseColor("#CBD5E1")
            canvas.drawText(String.format(Locale.US, "Z 剖面 · %.1fm %s", roomH, CEIL_NAMES[ceilShape]), x + 8f, y + ph - 3f, tinyPaint)
            tinyPaint.textSize = 21f
        }

        private fun intersectWall(ix: Float, iz: Float, mx: Float, mz: Float): Pair<Float, Float>? {
            val dx = mx - ix
            val dz = mz - iz
            if (ix < 0f && dx > 0.001f) return Pair(0f, (iz + dz * (-ix / dx)).coerceIn(0f, roomD))
            if (ix > roomW && dx < -0.001f) return Pair(roomW, (iz + dz * ((roomW - ix) / dx)).coerceIn(0f, roomD))
            if (iz < 0f && dz > 0.001f) return Pair((ix + dx * (-iz / dz)).coerceIn(0f, roomW), 0f)
            if (iz > roomD && dz < -0.001f) return Pair((ix + dx * ((roomD - iz) / dz)).coerceIn(0f, roomW), roomD)
            return null
        }

        override fun onTouchEvent(event: MotionEvent): Boolean {
            val tx = event.x
            val ty = event.y
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    val now = System.currentTimeMillis()
                    val isDoubleTap = (now - lastTapMs < 320L) && (hypot(tx - lastTapX, ty - lastTapY) < 60f)
                    lastTapMs = now
                    lastTapX = tx
                    lastTapY = ty

                    // Double-tap on a vertex deletes it (keep minimum triangle)
                    if (isDoubleTap && polyPts.size > 3) {
                        for (i in polyPts.indices) {
                            val px = roomRect.left + polyPts[i].first * roomRect.width()
                            val pz = roomRect.top + polyPts[i].second * roomRect.height()
                            if (hypot(tx - px, ty - pz) < 38f) {
                                polyPts.removeAt(i)
                                pushPolygon()
                                return true
                            }
                        }
                    }

                    // Double-tap near any wall inserts a new vertex
                    if (isDoubleTap && polyPts.size < 16 && roomRect.width() > 20f && roomRect.height() > 20f) {
                        val nx = ((tx - roomRect.left) / roomRect.width()).coerceIn(0f, 1f)
                        val nz = ((ty - roomRect.top) / roomRect.height()).coerceIn(0f, 1f)
                        var bestEdge = -1
                        var bestDist = 0.14f
                        for (i in polyPts.indices) {
                            val a = polyPts[i]
                            val b = polyPts[(i + 1) % polyPts.size]
                            val abx = b.first - a.first; val abz = b.second - a.second
                            val len2 = abx * abx + abz * abz
                            val t = if (len2 > 1e-5f) (((nx - a.first) * abx + (nz - a.second) * abz) / len2).coerceIn(0f, 1f) else 0f
                            val d = hypot(nx - (a.first + abx * t), nz - (a.second + abz * t))
                            if (d < bestDist) { bestDist = d; bestEdge = i }
                        }
                        if (bestEdge >= 0) {
                            polyPts.add(bestEdge + 1, Pair(nx, nz))
                            pushPolygon()
                            return true
                        }
                    }

                    val sBaseX = if (sourceMode == 1) (srcX - srcWidth * 0.5f).coerceIn(0.2f, roomW - 0.2f) else srcX
                    val srcAng = kotlin.math.atan2(kotlin.math.cos(srcYaw), kotlin.math.sin(srcYaw))
                    val sHx = wx(sBaseX) + kotlin.math.cos(srcAng) * 84f
                    val sHz = wz(srcZ) + kotlin.math.sin(srcAng) * 84f
                    val micAng = kotlin.math.atan2(-kotlin.math.cos(micYaw), -kotlin.math.sin(micYaw))
                    val mHx = wx(micX) + kotlin.math.cos(micAng) * 88f
                    val mHz = wz(micZ) + kotlin.math.sin(micAng) * 88f

                    val dSrcHandle = hypot(tx - sHx, ty - sHz)
                    val dMicHandle = hypot(tx - mHx, ty - mHz)
                    val dCorner = hypot(tx - roomRect.right, ty - roomRect.bottom)
                    val dSrc = hypot(tx - wx(srcX), ty - wz(srcZ))
                    val dMic = hypot(tx - wx(micX), ty - wz(micZ))
                    var hitVert = -1
                    for (i in polyPts.indices) {
                        val px = roomRect.left + polyPts[i].first * roomRect.width()
                        val pz = roomRect.top + polyPts[i].second * roomRect.height()
                        if (hypot(tx - px, ty - pz) < 34f) { hitVert = i; break }
                    }
                    dragMode = when {
                        dSrcHandle < 38f -> 5
                        dMicHandle < 38f -> 6
                        dCorner < 44f -> 3
                        dSrc < 48f -> 1
                        dMic < 48f -> 2
                        hitVert >= 0 -> { dragVertexIdx = hitVert; 4 }
                        else -> 0
                    }
                    if (dragMode != 0) parent?.requestDisallowInterceptTouchEvent(true)
                    return dragMode != 0
                }
                MotionEvent.ACTION_MOVE -> {
                    if (dragMode == 1) {
                        srcX = ((tx - roomRect.left) / scale).coerceIn(0.3f, roomW - 0.3f)
                        srcZ = ((ty - roomRect.top) / scale).coerceIn(0.3f, roomD - 0.3f)
                        pushAll()
                    } else if (dragMode == 2) {
                        micX = ((tx - roomRect.left) / scale).coerceIn(0.3f, roomW - 0.3f)
                        micZ = ((ty - roomRect.top) / scale).coerceIn(0.3f, roomD - 0.3f)
                        pushAll()
                    } else if (dragMode == 3) {
                        // Proportional scaling keeps S & M visually anchored in the room!
                        val oldW = roomW.coerceAtLeast(0.5f)
                        val oldD = roomD.coerceAtLeast(0.5f)
                        val nw = ((tx - roomRect.left) / scale).coerceIn(2.0f, 30.0f)
                        val nd = ((ty - roomRect.top) / scale).coerceIn(2.0f, 30.0f)
                        val sxRatio = nw / oldW
                        val szRatio = nd / oldD
                        roomW = nw
                        roomD = nd
                        srcX = (srcX * sxRatio).coerceIn(0.3f, roomW - 0.3f)
                        srcZ = (srcZ * szRatio).coerceIn(0.3f, roomD - 0.3f)
                        micX = (micX * sxRatio).coerceIn(0.3f, roomW - 0.3f)
                        micZ = (micZ * szRatio).coerceIn(0.3f, roomD - 0.3f)
                        pushAll()
                    } else if (dragMode == 5) {
                        val sBaseX = if (sourceMode == 1) (srcX - srcWidth * 0.5f).coerceIn(0.2f, roomW - 0.2f) else srcX
                        srcYaw = kotlin.math.atan2(tx - wx(sBaseX), ty - wz(srcZ))
                        pushAll()
                    } else if (dragMode == 6) {
                        micYaw = kotlin.math.atan2(-(tx - wx(micX)), -(ty - wz(micZ)))
                        pushAll()
                    } else if (dragMode == 4 && dragVertexIdx in polyPts.indices) {
                        val nx = ((tx - roomRect.left) / roomRect.width()).coerceIn(0f, 1f)
                        val nz = ((ty - roomRect.top) / roomRect.height()).coerceIn(0f, 1f)
                        polyPts[dragVertexIdx] = Pair(nx, nz)
                        pushPolygon()
                    }
                    return dragMode != 0
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    dragMode = 0
                    parent?.requestDisallowInterceptTouchEvent(false)
                    return true
                }
            }
            return super.onTouchEvent(event)
        }
    }
}
